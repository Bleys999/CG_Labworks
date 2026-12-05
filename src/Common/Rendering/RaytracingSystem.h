#pragma once

#include "../D3D12/d3dUtil.h"
#include <DirectXMath.h>
#include <vector>

class Scene;

struct RtBlas
{
    Microsoft::WRL::ComPtr<ID3D12Resource> Result;
    Microsoft::WRL::ComPtr<ID3D12Resource> Scratch;
    D3D12_GPU_VIRTUAL_ADDRESS GpuAddress = 0;
};

class RaytracingSystem
{
public:
    bool Initialize(ID3D12Device* device);
    bool IsSupported() const { return mSupported; }

    bool BuildFromScene(Scene& scene, ID3D12GraphicsCommandList* cmdList);
    void UpdateFromScene(Scene& scene, ID3D12GraphicsCommandList* cmdList);

    ID3D12Resource* GetTlas() const { return mTlas.Get(); }
    D3D12_GPU_VIRTUAL_ADDRESS GetTlasAddress() const { return mTlasAddress; }
    bool IsSceneBuilt() const { return mBuilt; }

private:
    UINT CreateBlas(
        ID3D12GraphicsCommandList* cmdList,
        ID3D12Resource* vb,
        UINT stride,
        UINT vertexCount,
        ID3D12Resource* ib,
        UINT indexCount,
        DXGI_FORMAT indexFormat);

    bool BuildTlas(ID3D12GraphicsCommandList* cmdList, const std::vector<D3D12_RAYTRACING_INSTANCE_DESC>& instances, bool update);
    void WriteInstances(const std::vector<D3D12_RAYTRACING_INSTANCE_DESC>& instances);
    void WorldToInstanceDesc(const DirectX::XMMATRIX& world, UINT blasIndex, D3D12_RAYTRACING_INSTANCE_DESC& desc) const;

    bool mSupported = false;
    bool mBuilt = false;
    bool mTlasGpuBuilt = false;
    Microsoft::WRL::ComPtr<ID3D12Device5> mDevice5;
    ID3D12Device* mDevice = nullptr;

    std::vector<RtBlas> mBlas;
    Microsoft::WRL::ComPtr<ID3D12Resource> mTlas;
    Microsoft::WRL::ComPtr<ID3D12Resource> mTlasScratch;
    Microsoft::WRL::ComPtr<ID3D12Resource> mInstanceUpload;
    D3D12_GPU_VIRTUAL_ADDRESS mTlasAddress = 0;
    UINT64 mTlasScratchSize = 0;
    UINT mTerrainBlasIndex = UINT_MAX;
    UINT mBoxBlasIndex = UINT_MAX;
};
