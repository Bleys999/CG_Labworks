#pragma once

#include "GBuffer.h"
#include "IblMaps.h"
#include "../D3D12/d3dUtil.h"
#include "../Assets/Texture.h"
#include "../Scene/Camera.h"
#include "RaytracingSystem.h"
#include "../Core/Config.h"
#include <memory>
#include <vector>

class Scene;

enum class ShadowRenderMode : UINT
{
    Off = 0,
    HardCsm = 1,
    SoftRt = 2
};

struct RtShadowConstants
{
    DirectX::XMFLOAT4 LightDir = { 0.0f, -1.0f, 0.0f, 0.0f };
    DirectX::XMFLOAT4 RtParams = {};
    DirectX::XMFLOAT4X4 InvViewProj = MathHelper::Identity4x4();
};

struct RtDenoiseConstants
{
    DirectX::XMFLOAT4X4 InvViewProj = MathHelper::Identity4x4();
    DirectX::XMFLOAT4 Camera = {};
    DirectX::XMFLOAT4 Params = {};
};

static constexpr UINT kMaxPointLights = 8;
static constexpr UINT kMaxSpotLights = 4;

struct DeferredLightingConstants
{
    DirectX::XMFLOAT4 DirectionalDir = { 0.90f, -0.24f, 0.28f, 0.0f };
    DirectX::XMFLOAT4 DirectionalColor = { 1.0f, 0.42f, 0.16f, 4.5f };
    DirectX::XMFLOAT4 AmbientColor = { 0.06f, 0.06f, 0.07f, 1.0f };
    DirectX::XMFLOAT4 CameraWorld = { 0.0f, 0.0f, 0.0f, 0.0f };
    DirectX::XMFLOAT4 CameraLook = { 0.0f, 0.0f, 1.0f, 0.0f };
    UINT PointCount = 0;
    UINT SpotCount = 0;
    UINT DebugMode = 0;
    UINT Pad = 0;
    DirectX::XMFLOAT4 PointPosRange[kMaxPointLights] = {};
    DirectX::XMFLOAT4 PointColorIntensity[kMaxPointLights] = {};
    DirectX::XMFLOAT4 SpotPosRange[kMaxSpotLights] = {};
    DirectX::XMFLOAT4 SpotDirCosine[kMaxSpotLights] = {};
    DirectX::XMFLOAT4 SpotColorIntensity[kMaxSpotLights] = {};
    DirectX::XMFLOAT4X4 CascadeViewProj[4] = {};
    DirectX::XMFLOAT4 CascadeSplits = {};
    DirectX::XMFLOAT4 ShadowParams = {};
    DirectX::XMFLOAT4 CameraRight = { 1.0f, 0.0f, 0.0f, 0.0f };
    DirectX::XMFLOAT4 CameraUp = { 0.0f, 1.0f, 0.0f, 0.0f };
    DirectX::XMFLOAT4 IblParams = { 1.0f, 5.0f, 0.0f, 0.0f };
    DirectX::XMFLOAT4X4 InvViewProj = MathHelper::Identity4x4();
};

struct PostProcessConstants
{
    DirectX::XMFLOAT3 CameraWorld = { 0.0f, 0.0f, 0.0f };
    float AtmEnable = 0.0f;
    DirectX::XMFLOAT3 SunDir = { 0.0f, 1.0f, 0.0f };
    float AtmObject = 1.0f;
    DirectX::XMFLOAT3 BetaR = { 0.0f, 0.0f, 0.0f };
    float MieG = 0.758f;
    DirectX::XMFLOAT3 BetaM = { 0.0f, 0.0f, 0.0f };
    float SunIntensity = 1.0f;
    DirectX::XMFLOAT3 SunColor = { 1.0f, 1.0f, 1.0f };
    float AtmOpticalHeight = 12000.0f;
    float BloomThreshold = 0.55f;
    float BloomIntensity = 0.65f;
    DirectX::XMFLOAT2 InvScreenSize = { 0.0f, 0.0f };
    float EdgeStrength = 0.9f;
    float Fisheye = 0.0f;
    float ShowVelocity = 0.0f;
    float VelocityScale = 32.0f;
    float PostPad0 = 0.0f;
    float PostPad1 = 0.0f;
    float PostPad2 = 0.0f;
    float PostPad3 = 0.0f;
    DirectX::XMFLOAT4X4 InvViewProj = MathHelper::Identity4x4();
    float Pad[16] = {};
};
static_assert(sizeof(PostProcessConstants) == 256, "PostProcessConstants must be 256 bytes");

struct TaaConstants
{
    DirectX::XMFLOAT4X4 InvJitteredViewProj = MathHelper::Identity4x4();
    DirectX::XMFLOAT4X4 UnjitteredViewProj = MathHelper::Identity4x4();
    DirectX::XMFLOAT4X4 PrevUnjitteredViewProj = MathHelper::Identity4x4();
    DirectX::XMFLOAT4X4 JitteredViewProj = MathHelper::Identity4x4();
    DirectX::XMFLOAT2 InvScreen = { 0.0f, 0.0f };
    float HasHistory = 0.0f;
    float ClampHistory = 1.0f;
    float BlendCurrent = 0.1f;
    float Pad0 = 0.0f;
    float Pad1 = 0.0f;
    float Pad2 = 0.0f;
};

struct ShadowPassConstants
{
    DirectX::XMFLOAT4X4 LightViewProj = MathHelper::Identity4x4();
};

class RenderingSystem
{
public:
    bool Initialize(ID3D12Device* device);
    bool InitIbl(ID3D12Device* device, ID3D12GraphicsCommandList* cmdList);
    void ReleaseIblUploads() { mIbl.ReleaseUploads(); }
    bool LoadCascadeTiles(ID3D12Device* device, ID3D12GraphicsCommandList* cmdList);
    void ReleaseCascadeTileUploads();
    void Resize(ID3D12Device* device, UINT width, UINT height);

    GBuffer& GetGBuffer() { return mGBuffer; }

    void ApplyGeometryPass(ID3D12GraphicsCommandList* cmdList) const;
    ID3D12PipelineState* GetGeometryPSO() const { return mGeometryPSO.Get(); }

    void ApplyTessellationPass(ID3D12GraphicsCommandList* cmdList) const;
    void ApplyTessellationCapture(ID3D12GraphicsCommandList* cmdList) const;
    ID3D12PipelineState* GetTessellationPSO() const { return mTessellationPSO.Get(); }
    void SetTessBaked(bool baked) { mTessBaked = baked; }
    bool IsTessBaked() const { return mTessBaked; }

    void ApplyShadowPass(ID3D12GraphicsCommandList* cmdList) const;
    void SetShadowCascadeTarget(ID3D12GraphicsCommandList* cmdList, UINT cascadeIndex) const;
    void BeginShadowPass(ID3D12GraphicsCommandList* cmdList);
    void EndShadowPass(ID3D12GraphicsCommandList* cmdList);
    DirectX::XMMATRIX GetCascadeView(UINT cascadeIndex) const;
    DirectX::XMMATRIX GetCascadeProj(UINT cascadeIndex) const;
    UINT GetCurrentShadowCascade() const { return mCurrentShadowCascade; }
    D3D12_GPU_VIRTUAL_ADDRESS GetShadowPassCBAddress(UINT cascadeIndex) const;

    void SetShadowDebugMode(UINT mode);
    UINT GetShadowDebugMode() const { return mLightingCpu.DebugMode; }
    void SetShadowCasterBounds(const DirectX::BoundingBox& bounds);
    void SetSpotCount(UINT count);
    void SetPointCount(UINT count);
    void SetPointLight(UINT index, const DirectX::XMFLOAT4& posRange, const DirectX::XMFLOAT4& colorIntensity);
    void SetSpotLight(UINT index, const DirectX::XMFLOAT4& posRange, const DirectX::XMFLOAT4& dirCosine, const DirectX::XMFLOAT4& colorIntensity);

    void UpdateLightingConstants(const Camera& camera);
    void DrawDeferredLighting(
        ID3D12GraphicsCommandList* cmdList,
        const D3D12_VIEWPORT& viewport,
        const D3D12_RECT& scissor);
    void DrawPostProcess(
        ID3D12GraphicsCommandList* cmdList,
        D3D12_CPU_DESCRIPTOR_HANDLE backBufferRtv,
        const D3D12_VIEWPORT& viewport,
        const D3D12_RECT& scissor);

    void ApplyCameraJitter(Camera& camera);
    bool WantsVelocityPass() const { return mTaaEnabled || mShowVelocity; }
    void BeginCameraVelocity(
        ID3D12GraphicsCommandList* cmdList,
        const Camera& camera,
        const D3D12_VIEWPORT& viewport,
        const D3D12_RECT& scissor);
    void BeginObjectVelocity(ID3D12GraphicsCommandList* cmdList);
    void EndVelocityPass(ID3D12GraphicsCommandList* cmdList);
    void ResolveTaa(
        ID3D12GraphicsCommandList* cmdList,
        const D3D12_VIEWPORT& viewport,
        const D3D12_RECT& scissor);
    void RememberCamera(const Camera& camera);
    void InvalidateTaaHistory();

    void ToggleTaa();
    bool IsTaaEnabled() const { return mTaaEnabled; }
    void ToggleTaaClamp() { mTaaClamp = !mTaaClamp; InvalidateTaaHistory(); }
    bool IsTaaClampEnabled() const { return mTaaClamp; }
    void ToggleVelocityView() { mShowVelocity = !mShowVelocity; }
    bool IsVelocityView() const { return mShowVelocity; }

    void ToggleFogEnabled() { mAtmosphereEnabled = !mAtmosphereEnabled; }
    bool IsFogEnabled() const { return mAtmosphereEnabled; }
    void ToggleObjectAtmosphere() { mObjectAtmosphereEnabled = !mObjectAtmosphereEnabled; }
    bool IsObjectAtmosphereEnabled() const { return mObjectAtmosphereEnabled; }
    void SetAtmospherePresetClean();
    void SetAtmospherePresetDirty();
    void AdjustRayleighScale(float delta);
    void AdjustMieScale(float delta);
    void AdjustSunArcAngle(float delta);
    float GetSunArcAngle() const { return mSunArcAngle; }
    float GetRayleighScale() const { return mRayleighScale; }
    float GetMieScale() const { return mMieScale; }
    bool IsDirtyAtmospherePreset() const { return mDirtyAtmospherePreset; }
    void ToggleEdgeEnabled() { mEdgeEnabled = !mEdgeEnabled; }
    bool IsEdgeEnabled() const { return mEdgeEnabled; }
    void ToggleFisheye() { mFisheyeEnabled = !mFisheyeEnabled; }
    bool IsFisheyeEnabled() const { return mFisheyeEnabled; }
    void CycleNdfMode() { mNdfMode = (mNdfMode + 1) % 2; }
    UINT GetNdfMode() const { return mNdfMode; }

    bool InitRaytracing(Scene& scene, ID3D12GraphicsCommandList* cmdList);
    void UpdateRaytracing(Scene& scene, ID3D12GraphicsCommandList* cmdList);
    void CycleShadowMode();
    void SetShadowMode(ShadowRenderMode mode);
    UINT GetShadowMode() const { return (UINT)mShadowMode; }
    bool IsRtSupported() const { return mRaytracing.IsSupported() && mRtReady; }
    void ToggleRtFilter() { mRtFilter = !mRtFilter; }
    bool IsRtFilterEnabled() const { return mRtFilter; }
    void AdjustSunAngularRadius(float delta);
    float GetSunAngularRadius() const { return mSunAngularRadius; }

private:
    void BuildGeometryPass(ID3D12Device* device);
    void BuildTessellationPass(ID3D12Device* device);
    void BuildShadowPass(ID3D12Device* device);
    void BuildLightingPass(ID3D12Device* device);
    void BuildPostPass(ID3D12Device* device);
    void BuildTaaPass(ID3D12Device* device);
    void CreateSceneTarget(ID3D12Device* device, UINT width, UINT height);
    void CreateTaaTargets(ID3D12Device* device, UINT width, UINT height);
    void FillTaaConstants(const Camera& camera);
    void UpdateTaaSrvs(ID3D12Device* device);
    void FillAtmosphereConstants(PostProcessConstants& pc) const;
    void ApplySunFromArcAngle();
    void InitDefaultLights();
    void CreateShadowMaps(ID3D12Device* device);
    void UpdateLightingSrvs(ID3D12Device* device);
    void UpdatePostSrvs(ID3D12Device* device);
    void BuildRtPass(ID3D12Device* device);
    void CreateRtTargets(ID3D12Device* device, UINT width, UINT height);
    void UpdateRtSrvs(ID3D12Device* device);
    void UpdateRtDenoiseSrvs(ID3D12Device* device);
    void DrawRtVisibility(ID3D12GraphicsCommandList* cmdList, const D3D12_VIEWPORT& viewport, const D3D12_RECT& scissor);
    Microsoft::WRL::ComPtr<ID3DBlob> LoadShaderBinary(const wchar_t* fileName) const;
    void UpdateShadowCascades(const Camera& camera);
    void DrawFullscreenTriangle(ID3D12GraphicsCommandList* cmdList) const;

private:
    GBuffer mGBuffer;
    IblMaps mIbl;
    std::unique_ptr<Texture> mCascadeTiles[4];

    Microsoft::WRL::ComPtr<ID3D12RootSignature> mGeometryRootSignature;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> mGeometryPSO;
    Microsoft::WRL::ComPtr<ID3DBlob> mGeometryVs;
    Microsoft::WRL::ComPtr<ID3DBlob> mGeometryPs;
    std::vector<D3D12_INPUT_ELEMENT_DESC> mGeometryInputLayout;

    Microsoft::WRL::ComPtr<ID3D12RootSignature> mTessellationRootSignature;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> mTessellationPSO;
    Microsoft::WRL::ComPtr<ID3DBlob> mTessVs;
    Microsoft::WRL::ComPtr<ID3DBlob> mTessHs;
    Microsoft::WRL::ComPtr<ID3DBlob> mTessDs;
    Microsoft::WRL::ComPtr<ID3DBlob> mTessPs;
    Microsoft::WRL::ComPtr<ID3DBlob> mTessBakedVs;
    Microsoft::WRL::ComPtr<ID3DBlob> mTessBakeVs;
    Microsoft::WRL::ComPtr<ID3DBlob> mTessBakeHs;
    Microsoft::WRL::ComPtr<ID3DBlob> mTessBakeDs;
    Microsoft::WRL::ComPtr<ID3DBlob> mTessBakeGs;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> mTessBakedPSO;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> mTessCapturePSO;
    bool mTessBaked = false;
    std::vector<D3D12_INPUT_ELEMENT_DESC> mTessellationInputLayout;

    Microsoft::WRL::ComPtr<ID3D12RootSignature> mLightingRootSignature;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> mLightingPSO;
    Microsoft::WRL::ComPtr<ID3DBlob> mLightingVs;
    Microsoft::WRL::ComPtr<ID3DBlob> mLightingPs;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> mLightingSrvHeap;

    Microsoft::WRL::ComPtr<ID3D12RootSignature> mPostRootSignature;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> mPostPSO;
    Microsoft::WRL::ComPtr<ID3DBlob> mPostVs;
    Microsoft::WRL::ComPtr<ID3DBlob> mPostPs;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> mPostSrvHeap;
    Microsoft::WRL::ComPtr<ID3D12Resource> mSceneColor;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> mSceneRtvHeap;
    D3D12_CPU_DESCRIPTOR_HANDLE mSceneRtv{};
    D3D12_RESOURCE_STATES mSceneState = D3D12_RESOURCE_STATE_RENDER_TARGET;
    std::unique_ptr<UploadBuffer<PostProcessConstants>> mPostCB;
    bool mAtmosphereEnabled = true;
    bool mObjectAtmosphereEnabled = true;
    bool mDirtyAtmospherePreset = false;
    float mRayleighScale = 1.0f;
    float mMieScale = 0.35f;
    float mSunArcAngle = 0.22f;
    bool mEdgeEnabled = false;
    bool mFisheyeEnabled = false;
    bool mTaaEnabled = false;
    bool mTaaClamp = true;
    bool mShowVelocity = false;
    bool mTaaHistoryValid = false;
    bool mPrevCameraValid = false;
    bool mTaaResolved = false;
    UINT mTaaRead = 0;
    UINT mHaltonIndex = 0;
    DirectX::XMFLOAT4X4 mPrevUnjitteredViewProj = MathHelper::Identity4x4();
    TaaConstants mTaaCpu = {};
    std::unique_ptr<UploadBuffer<TaaConstants>> mTaaCB;
    Microsoft::WRL::ComPtr<ID3D12Resource> mHistory[2];
    Microsoft::WRL::ComPtr<ID3D12Resource> mVelocity;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> mTaaRtvHeap;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> mTaaSrvHeap;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> mTaaDepthHeap;
    D3D12_CPU_DESCRIPTOR_HANDLE mHistoryRtv[2] = {};
    D3D12_CPU_DESCRIPTOR_HANDLE mVelocityRtv = {};
    D3D12_RESOURCE_STATES mHistoryState[2] = {
        D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
        D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE
    };
    D3D12_RESOURCE_STATES mVelocityState = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> mVelocityRootSignature;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> mVelocityObjectRootSignature;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> mTaaRootSignature;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> mVelocityPSO;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> mVelocityObjectPSO;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> mTaaPSO;
    UINT mNdfMode = 0;
    UINT mSceneWidth = 0;
    UINT mSceneHeight = 0;

    static constexpr DXGI_FORMAT SceneFormat = DXGI_FORMAT_R16G16B16A16_FLOAT;

    Microsoft::WRL::ComPtr<ID3D12RootSignature> mShadowRootSignature;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> mShadowPSO;
    Microsoft::WRL::ComPtr<ID3DBlob> mShadowVs;
    Microsoft::WRL::ComPtr<ID3D12Resource> mShadowMaps;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> mShadowDsvHeap;
    D3D12_CPU_DESCRIPTOR_HANDLE mShadowDsv[4] = {};
    D3D12_VIEWPORT mShadowViewport = {};
    D3D12_RECT mShadowScissor = {};
    DirectX::XMFLOAT4X4 mCascadeView[4] = {};
    DirectX::XMFLOAT4X4 mCascadeProj[4] = {};
    std::unique_ptr<UploadBuffer<ShadowPassConstants>> mShadowPassCB;
    mutable UINT mCurrentShadowCascade = 0;
    bool mShadowShaderRead = false;
    ID3D12Device* mDevice = nullptr;

    std::unique_ptr<UploadBuffer<DeferredLightingConstants>> mLightingCB;

    DeferredLightingConstants mLightingCpu = {};
    DirectX::BoundingBox mShadowCasterBounds = {};
    bool mHasShadowCasterBounds = false;

    RaytracingSystem mRaytracing;
    ShadowRenderMode mShadowMode = ShadowRenderMode::HardCsm;
    bool mRtFilter = true;
    bool mRtReady = false;
    float mSunAngularRadius = Config::RtSunAngularRadius;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> mRtRootSignature;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> mRtPSO;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> mRtDenoiseRootSignature;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> mRtDenoisePSO;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> mRtSrvHeap;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> mRtDenoiseSrvHeap;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> mRtRawRtvHeap;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> mRtFilteredRtvHeap;
    Microsoft::WRL::ComPtr<ID3D12Resource> mRtRaw;
    Microsoft::WRL::ComPtr<ID3D12Resource> mRtFiltered;
    D3D12_CPU_DESCRIPTOR_HANDLE mRtRawRtv = {};
    D3D12_CPU_DESCRIPTOR_HANDLE mRtFilteredRtv = {};
    D3D12_RESOURCE_STATES mRtRawState = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    D3D12_RESOURCE_STATES mRtFilteredState = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    std::unique_ptr<UploadBuffer<RtShadowConstants>> mRtShadowCB;
    std::unique_ptr<UploadBuffer<RtDenoiseConstants>> mRtDenoiseCB;
};
