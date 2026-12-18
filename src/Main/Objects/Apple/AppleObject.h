#pragma once

#include "../../../Common/D3D12/d3dUtil.h"
#include "../../../Common/Scene/GameObject.h"
#include <memory>
#include <vector>

class RenderingSystem;
class TextureManager;
class Texture;

class AppleObject : public GameObject
{
public:
    explicit AppleObject(const std::string& name);
    void SetRenderingSystem(RenderingSystem* rendering) { mRendering = rendering; }

    virtual bool Initialize(ID3D12Device* device, ID3D12GraphicsCommandList* cmdList, TextureManager* textureManager) override;
    virtual void Update(const GameTimer& gt) override;
    virtual void Draw(ID3D12GraphicsCommandList* cmdList) override;
    virtual void UpdateConstantBuffer(DirectX::FXMMATRIX view, DirectX::FXMMATRIX proj) override;

    void Place(float x, float groundY, float z);
    void ToggleMeshletColors() { mMeshletDebug = !mMeshletDebug; }
    bool MeshletColors() const { return mMeshletDebug; }
    bool IsReady() const { return mReady; }
    UINT VertexCount() const { return mVertexCount; }
    UINT TriangleCount() const { return mTriangleCount; }
    UINT MeshletCount() const { return mMeshletCount; }

private:
    struct MeshConstants
    {
        DirectX::XMFLOAT4X4 WorldViewProj;
        DirectX::XMFLOAT4X4 World;
        float MeshletDebug = 0.0f;
        float Pad[3] = {};
    };

    bool LoadAndBuild(ID3D12Device* device, ID3D12GraphicsCommandList* cmdList, const std::string& objPath, const std::string& texPath);
    bool BuildPipeline(ID3D12Device* device);

    RenderingSystem* mRendering = nullptr;
    std::unique_ptr<UploadBuffer<MeshConstants>> mCB;
    std::shared_ptr<Texture> mAlbedo;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> mRootSignature;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> mPSO;
    Microsoft::WRL::ComPtr<ID3D12Resource> mVertices;
    Microsoft::WRL::ComPtr<ID3D12Resource> mMeshlets;
    Microsoft::WRL::ComPtr<ID3D12Resource> mUnique;
    Microsoft::WRL::ComPtr<ID3D12Resource> mPrims;
    std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> mUploads;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> mHeap;
    float mMinY = 0.0f;
    float mFitScale = 1.0f;
    UINT mVertexCount = 0;
    UINT mTriangleCount = 0;
    UINT mMeshletCount = 0;
    bool mReady = false;
    bool mMeshletDebug = false;
};
