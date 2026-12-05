#include "RaytracingSystem.h"
#include "../Scene/Scene.h"
#include "../../Main/Objects/Box/BoxObject.h"
#include "../../Main/Objects/Terrain/TerrainObject.h"
#include "../Core/Config.h"
#include <cstring>

using Microsoft::WRL::ComPtr;
using namespace DirectX;

bool RaytracingSystem::Initialize(ID3D12Device* device)
{
    mDevice = device;
    mSupported = false;
    mBuilt = false;

    D3D12_FEATURE_DATA_D3D12_OPTIONS5 options5 = {};
    if (FAILED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS5, &options5, sizeof(options5))))
        return true;
    if (options5.RaytracingTier == D3D12_RAYTRACING_TIER_NOT_SUPPORTED)
        return true;

    ComPtr<ID3D12Device5> device5;
    if (FAILED(device->QueryInterface(IID_PPV_ARGS(&device5))))
        return true;

    mDevice5 = device5;
    mSupported = true;
    return true;
}

UINT RaytracingSystem::CreateBlas(
    ID3D12GraphicsCommandList* cmdList,
    ID3D12Resource* vb,
    UINT stride,
    UINT vertexCount,
    ID3D12Resource* ib,
    UINT indexCount,
    DXGI_FORMAT indexFormat)
{
    if (!mSupported || !vb || !ib || vertexCount == 0 || indexCount == 0)
        return UINT_MAX;

    ComPtr<ID3D12GraphicsCommandList4> cmd4;
    if (FAILED(cmdList->QueryInterface(IID_PPV_ARGS(&cmd4))))
        return UINT_MAX;

    D3D12_RAYTRACING_GEOMETRY_DESC geom = {};
    geom.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
    geom.Flags = D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE;
    geom.Triangles.VertexBuffer.StartAddress = vb->GetGPUVirtualAddress();
    geom.Triangles.VertexBuffer.StrideInBytes = stride;
    geom.Triangles.VertexCount = vertexCount;
    geom.Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
    geom.Triangles.IndexBuffer = ib->GetGPUVirtualAddress();
    geom.Triangles.IndexCount = indexCount;
    geom.Triangles.IndexFormat = indexFormat;

    D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS inputs = {};
    inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
    inputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
    inputs.NumDescs = 1;
    inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
    inputs.pGeometryDescs = &geom;

    D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO info = {};
    mDevice5->GetRaytracingAccelerationStructurePrebuildInfo(&inputs, &info);

    ComPtr<ID3D12Resource> scratch;
    ComPtr<ID3D12Resource> result;
    ThrowIfFailed(mDevice5->CreateCommittedResource(
        &CD3DX12_HEAP_PROPERTIES(D3D12_HEAP_TYPE_DEFAULT),
        D3D12_HEAP_FLAG_NONE,
        &CD3DX12_RESOURCE_DESC::Buffer(info.ScratchDataSizeInBytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS),
        D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
        nullptr,
        IID_PPV_ARGS(&scratch)));
    ThrowIfFailed(mDevice5->CreateCommittedResource(
        &CD3DX12_HEAP_PROPERTIES(D3D12_HEAP_TYPE_DEFAULT),
        D3D12_HEAP_FLAG_NONE,
        &CD3DX12_RESOURCE_DESC::Buffer(info.ResultDataMaxSizeInBytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS),
        D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE,
        nullptr,
        IID_PPV_ARGS(&result)));

    D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC build = {};
    build.Inputs = inputs;
    build.ScratchAccelerationStructureData = scratch->GetGPUVirtualAddress();
    build.DestAccelerationStructureData = result->GetGPUVirtualAddress();
    cmd4->BuildRaytracingAccelerationStructure(&build, 0, nullptr);
    auto uav = CD3DX12_RESOURCE_BARRIER::UAV(result.Get());
    cmd4->ResourceBarrier(1, &uav);

    RtBlas blas;
    blas.Result = result;
    blas.Scratch = scratch;
    blas.GpuAddress = result->GetGPUVirtualAddress();
    mBlas.push_back(std::move(blas));
    return (UINT)mBlas.size() - 1;
}

void RaytracingSystem::WorldToInstanceDesc(const XMMATRIX& world, UINT blasIndex, D3D12_RAYTRACING_INSTANCE_DESC& desc) const
{
    XMFLOAT3X4 m;
    XMStoreFloat3x4(&m, world);
    memcpy(desc.Transform, &m, sizeof(m));
    desc.InstanceID = 0;
    desc.InstanceMask = 0xFF;
    desc.InstanceContributionToHitGroupIndex = 0;
    desc.Flags = D3D12_RAYTRACING_INSTANCE_FLAG_NONE;
    desc.AccelerationStructure = mBlas[blasIndex].GpuAddress;
}

void RaytracingSystem::WriteInstances(const std::vector<D3D12_RAYTRACING_INSTANCE_DESC>& instances)
{
    const UINT bytes = (UINT)instances.size() * sizeof(D3D12_RAYTRACING_INSTANCE_DESC);
    if (!mInstanceUpload || mInstanceUpload->GetDesc().Width < bytes)
    {
        mInstanceUpload.Reset();
        ThrowIfFailed(mDevice->CreateCommittedResource(
            &CD3DX12_HEAP_PROPERTIES(D3D12_HEAP_TYPE_UPLOAD),
            D3D12_HEAP_FLAG_NONE,
            &CD3DX12_RESOURCE_DESC::Buffer(bytes),
            D3D12_RESOURCE_STATE_GENERIC_READ,
            nullptr,
            IID_PPV_ARGS(&mInstanceUpload)));
    }

    void* mapped = nullptr;
    ThrowIfFailed(mInstanceUpload->Map(0, nullptr, &mapped));
    memcpy(mapped, instances.data(), bytes);
    mInstanceUpload->Unmap(0, nullptr);
}

bool RaytracingSystem::BuildTlas(ID3D12GraphicsCommandList* cmdList, const std::vector<D3D12_RAYTRACING_INSTANCE_DESC>& instances, bool update)
{
    if (!mSupported || instances.empty() || !mInstanceUpload)
        return false;

    ComPtr<ID3D12GraphicsCommandList4> cmd4;
    if (FAILED(cmdList->QueryInterface(IID_PPV_ARGS(&cmd4))))
        return false;

    D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS inputs = {};
    inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
    inputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE |
        D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_UPDATE;
    inputs.NumDescs = (UINT)instances.size();
    inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
    inputs.InstanceDescs = mInstanceUpload->GetGPUVirtualAddress();

    D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO info = {};
    mDevice5->GetRaytracingAccelerationStructurePrebuildInfo(&inputs, &info);

    if (!mTlas)
    {
        ThrowIfFailed(mDevice5->CreateCommittedResource(
            &CD3DX12_HEAP_PROPERTIES(D3D12_HEAP_TYPE_DEFAULT),
            D3D12_HEAP_FLAG_NONE,
            &CD3DX12_RESOURCE_DESC::Buffer(info.ResultDataMaxSizeInBytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS),
            D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE,
            nullptr,
            IID_PPV_ARGS(&mTlas)));
        mTlasGpuBuilt = false;
    }

    const UINT64 scratchNeed = info.ScratchDataSizeInBytes > info.UpdateScratchDataSizeInBytes
        ? info.ScratchDataSizeInBytes
        : info.UpdateScratchDataSizeInBytes;
    if (!mTlasScratch || mTlasScratchSize < scratchNeed)
    {
        mTlasScratchSize = scratchNeed;
        mTlasScratch.Reset();
        ThrowIfFailed(mDevice5->CreateCommittedResource(
            &CD3DX12_HEAP_PROPERTIES(D3D12_HEAP_TYPE_DEFAULT),
            D3D12_HEAP_FLAG_NONE,
            &CD3DX12_RESOURCE_DESC::Buffer(mTlasScratchSize, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS),
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
            nullptr,
            IID_PPV_ARGS(&mTlasScratch)));
    }

    D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC build = {};
    build.Inputs = inputs;
    build.ScratchAccelerationStructureData = mTlasScratch->GetGPUVirtualAddress();
    build.DestAccelerationStructureData = mTlas->GetGPUVirtualAddress();
    if (update && mTlasGpuBuilt)
    {
        build.Inputs.Flags |= D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PERFORM_UPDATE;
        build.SourceAccelerationStructureData = mTlas->GetGPUVirtualAddress();
    }

    if (mTlasGpuBuilt)
    {
        auto uavBefore = CD3DX12_RESOURCE_BARRIER::UAV(mTlas.Get());
        cmd4->ResourceBarrier(1, &uavBefore);
    }
    cmd4->BuildRaytracingAccelerationStructure(&build, 0, nullptr);
    auto uav = CD3DX12_RESOURCE_BARRIER::UAV(mTlas.Get());
    cmd4->ResourceBarrier(1, &uav);

    mTlasAddress = mTlas->GetGPUVirtualAddress();
    mTlasGpuBuilt = true;
    return true;
}

bool RaytracingSystem::BuildFromScene(Scene& scene, ID3D12GraphicsCommandList* cmdList)
{
    if (!mSupported)
        return false;

    mBlas.clear();
    mTlas.Reset();
    mBuilt = false;
    mTlasGpuBuilt = false;
    mTlasAddress = 0;

    UINT terrainBlas = UINT_MAX;
    UINT boxBlas = UINT_MAX;

    if (TerrainObject* terrain = scene.GetTerrain())
    {
        if (terrain->EnsureRaytracingMesh(mDevice, cmdList))
        {
            const MeshGeometry* mesh = terrain->GetRaytracingMesh();
            if (mesh && mesh->VertexBufferGPU && mesh->IndexBufferGPU)
            {
                const UINT verts = mesh->VertexBufferByteSize / mesh->VertexByteStride;
                const SubmeshGeometry& sub = mesh->DrawArgs.at("rt");
                terrainBlas = CreateBlas(
                    cmdList, mesh->VertexBufferGPU.Get(), mesh->VertexByteStride, verts,
                    mesh->IndexBufferGPU.Get(), sub.IndexCount, mesh->IndexFormat);
            }
        }
    }

    if (GameObject* motion = scene.GetObject("MotionBox"))
    {
        if (auto* box = dynamic_cast<BoxObject*>(motion))
        {
            const MeshGeometry* geom = box->GetMeshGeometry();
            if (geom && geom->VertexBufferGPU && geom->IndexBufferGPU)
            {
                const UINT verts = geom->VertexBufferByteSize / geom->VertexByteStride;
                const SubmeshGeometry& sub = geom->DrawArgs.at("box");
                boxBlas = CreateBlas(
                    cmdList, geom->VertexBufferGPU.Get(), geom->VertexByteStride, verts,
                    geom->IndexBufferGPU.Get(), sub.IndexCount, geom->IndexFormat);
            }
        }
    }

    mTerrainBlasIndex = terrainBlas;
    mBoxBlasIndex = boxBlas;

    std::vector<D3D12_RAYTRACING_INSTANCE_DESC> instances;
    if (terrainBlas != UINT_MAX)
    {
        D3D12_RAYTRACING_INSTANCE_DESC inst = {};
        WorldToInstanceDesc(XMMatrixIdentity(), terrainBlas, inst);
        instances.push_back(inst);
    }
    if (boxBlas != UINT_MAX)
    {
        D3D12_RAYTRACING_INSTANCE_DESC inst = {};
        if (GameObject* motion = scene.GetObject("MotionBox"))
            WorldToInstanceDesc(motion->GetWorldMatrix(), boxBlas, inst);
        instances.push_back(inst);
    }

    if (instances.empty())
        return false;

    WriteInstances(instances);
    if (!BuildTlas(cmdList, instances, false))
        return false;

    mBuilt = true;
    return true;
}

void RaytracingSystem::UpdateFromScene(Scene& scene, ID3D12GraphicsCommandList* cmdList)
{
    if (!mSupported || !mBuilt)
        return;

    std::vector<D3D12_RAYTRACING_INSTANCE_DESC> instances;
    if (mTerrainBlasIndex != UINT_MAX)
    {
        D3D12_RAYTRACING_INSTANCE_DESC inst = {};
        WorldToInstanceDesc(XMMatrixIdentity(), mTerrainBlasIndex, inst);
        instances.push_back(inst);
    }
    if (mBoxBlasIndex != UINT_MAX)
    {
        D3D12_RAYTRACING_INSTANCE_DESC inst = {};
        if (GameObject* motion = scene.GetObject("MotionBox"))
            WorldToInstanceDesc(motion->GetWorldMatrix(), mBoxBlasIndex, inst);
        instances.push_back(inst);
    }
    if (instances.empty())
        return;

    WriteInstances(instances);
    BuildTlas(cmdList, instances, true);
}
