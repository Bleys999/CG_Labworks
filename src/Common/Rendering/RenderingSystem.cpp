#include "RenderingSystem.h"
#include "../Scene/Scene.h"
#include "../Core/Config.h"
#include <cmath>
#include <algorithm>
#include <cstring>
#include <fstream>
#include <vector>

using Microsoft::WRL::ComPtr;
using namespace DirectX;

namespace
{
    UINT CompileFlags()
    {
        UINT f = 0;
#if defined(DEBUG) || defined(_DEBUG)
        f |= D3DCOMPILE_DEBUG | D3DCOMPILE_SKIP_OPTIMIZATION;
#endif
        return f;
    }

    Microsoft::WRL::ComPtr<ID3DBlob> CompileShaderFile(const wchar_t* name, const char* entry, const char* target)
    {
        std::wstring a = std::wstring(L"..\\Shaders\\") + name;
        std::wstring b = std::wstring(L"Shaders\\") + name;
        ComPtr<ID3DBlob> blob;
        ComPtr<ID3DBlob> errors;
        HRESULT hr = D3DCompileFromFile(a.c_str(), nullptr, D3D_COMPILE_STANDARD_FILE_INCLUDE,
            entry, target, CompileFlags(), 0, &blob, &errors);
        if (FAILED(hr))
        {
            if (errors)
                OutputDebugStringA((char*)errors->GetBufferPointer());
            errors.Reset();
            hr = D3DCompileFromFile(b.c_str(), nullptr, D3D_COMPILE_STANDARD_FILE_INCLUDE,
                entry, target, CompileFlags(), 0, &blob, &errors);
            if (FAILED(hr) && errors)
                OutputDebugStringA((char*)errors->GetBufferPointer());
            ThrowIfFailed(hr);
        }
        return blob;
    }

    float Halton(int index, int base)
    {
        float f = 1.0f;
        float r = 0.0f;
        int i = index;
        while (i > 0)
        {
            f /= (float)base;
            r += f * (float)(i % base);
            i /= base;
        }
        return r;
    }
}

bool RenderingSystem::Initialize(ID3D12Device* device)
{
    mDevice = device;
    mTessBaked = Config::TessellationBaked;
    mLightingCB = std::make_unique<UploadBuffer<DeferredLightingConstants>>(device, 1, true);
    mShadowPassCB = std::make_unique<UploadBuffer<ShadowPassConstants>>(device, Config::ShadowCascadeCount, true);
    mPostCB = std::make_unique<UploadBuffer<PostProcessConstants>>(device, 1, true);
    InitDefaultLights();
    mRaytracing.Initialize(device);
    mRtShadowCB = std::make_unique<UploadBuffer<RtShadowConstants>>(device, 1, true);
    mRtDenoiseCB = std::make_unique<UploadBuffer<RtDenoiseConstants>>(device, 1, true);
    CreateShadowMaps(device);
    BuildGeometryPass(device);
    BuildTessellationPass(device);
    BuildShadowPass(device);
    BuildLightingPass(device);
    BuildPostPass(device);
    BuildTaaPass(device);
    if (mRaytracing.IsSupported())
        BuildRtPass(device);
    UpdateLightingSrvs(device);
    UpdatePostSrvs(device);
    return true;
}

bool RenderingSystem::InitIbl(ID3D12Device* device, ID3D12GraphicsCommandList* cmdList)
{
    if (!mIbl.Initialize(device, cmdList))
        return false;
    UpdateLightingSrvs(device);
    return true;
}

bool RenderingSystem::LoadCascadeTiles(ID3D12Device* device, ID3D12GraphicsCommandList* cmdList)
{
    const char* names[4] = {
        "monster.png",
        "cat.png",
        "Odyssey.png",
        "minecraft_tree.png"
    };
    const uint8_t fallback[4][3] = {
        { 180, 40, 40 },
        { 40, 160, 60 },
        { 210, 180, 40 },
        { 40, 80, 180 }
    };

    char exePath[MAX_PATH] = {};
    GetModuleFileNameA(nullptr, exePath, MAX_PATH);
    char* slash = strrchr(exePath, '\\');
    if (slash)
        *slash = 0;
    const std::string dir = std::string(exePath) + "\\models\\textures\\";

    for (int i = 0; i < 4; ++i)
    {
        auto tex = std::make_unique<Texture>();
        if (!tex->Load(device, cmdList, dir + names[i]))
        {
            tex = std::make_unique<Texture>();
            if (!tex->Create1x1RGBA8(device, cmdList, fallback[i][0], fallback[i][1], fallback[i][2], 255))
                return false;
        }
        mCascadeTiles[i] = std::move(tex);
    }

    UpdateLightingSrvs(device);
    return true;
}

void RenderingSystem::ReleaseCascadeTileUploads()
{
    for (int i = 0; i < 4; ++i)
    {
        if (mCascadeTiles[i])
            mCascadeTiles[i]->ReleaseUpload();
    }
}

void RenderingSystem::Resize(ID3D12Device* device, UINT width, UINT height)
{
    mGBuffer.Resize(device, width, height);
    CreateSceneTarget(device, width, height);
    CreateRtTargets(device, width, height);
    UpdateLightingSrvs(device);
    UpdatePostSrvs(device);
}

void RenderingSystem::InitDefaultLights()
{
    mSunArcAngle = 0.22f;
    ApplySunFromArcAngle();
    mLightingCpu.PointCount = 0;
    mLightingCpu.SpotCount = 0;
}

void RenderingSystem::UpdateLightingConstants(const Camera& camera)
{
    XMVECTOR eye = camera.GetPosition();
    XMStoreFloat3(reinterpret_cast<XMFLOAT3*>(&mLightingCpu.CameraWorld), eye);
    XMStoreFloat3(reinterpret_cast<XMFLOAT3*>(&mLightingCpu.CameraLook), camera.GetLook());
    mLightingCpu.CameraWorld.w = camera.GetAspect();
    mLightingCpu.CameraLook.w = tanf(0.5f * camera.GetFovY());
    UpdateShadowCascades(camera);

    float nBias = 0.8f;
    if (mHasShadowCasterBounds)
    {
        const XMFLOAT3 e = mShadowCasterBounds.Extents;
        const float r = (std::max)(e.x, (std::max)(e.y, e.z));
        nBias = (std::max)(0.8f, r * 0.0008f);
    }
    mLightingCpu.ShadowParams = XMFLOAT4(1.0f / (float)Config::ShadowMapSize, 0.0015f, (float)Config::ShadowCascadeCount, nBias);
    XMStoreFloat3(reinterpret_cast<XMFLOAT3*>(&mLightingCpu.CameraRight), camera.GetRight());
    XMStoreFloat3(reinterpret_cast<XMFLOAT3*>(&mLightingCpu.CameraUp), camera.GetUp());
    mLightingCpu.IblParams = XMFLOAT4(Config::IblIntensity, (float)mIbl.PrefilterMipCount(), (float)mNdfMode, (float)mShadowMode);
    XMMATRIX invViewProj = XMMatrixInverse(nullptr, camera.GetView() * camera.GetProj());
    XMStoreFloat4x4(&mLightingCpu.InvViewProj, XMMatrixTranspose(invViewProj));
    mLightingCB->CopyData(0, mLightingCpu);
}

void RenderingSystem::SetShadowDebugMode(UINT mode)
{
    mLightingCpu.DebugMode = mode;
}

void RenderingSystem::SetSpotCount(UINT count)
{
    mLightingCpu.SpotCount = (std::min)(count, kMaxSpotLights);
}

void RenderingSystem::SetPointCount(UINT count)
{
    mLightingCpu.PointCount = (std::min)(count, kMaxPointLights);
}

void RenderingSystem::SetPointLight(UINT index, const XMFLOAT4& posRange, const XMFLOAT4& colorIntensity)
{
    if (index >= kMaxPointLights)
        return;
    mLightingCpu.PointPosRange[index] = posRange;
    mLightingCpu.PointColorIntensity[index] = colorIntensity;
}

void RenderingSystem::SetSpotLight(UINT index, const XMFLOAT4& posRange, const XMFLOAT4& dirCosine, const XMFLOAT4& colorIntensity)
{
    if (index >= kMaxSpotLights)
        return;
    mLightingCpu.SpotPosRange[index] = posRange;
    mLightingCpu.SpotDirCosine[index] = dirCosine;
    mLightingCpu.SpotColorIntensity[index] = colorIntensity;
}

void RenderingSystem::SetShadowCasterBounds(const BoundingBox& bounds)
{
    mShadowCasterBounds = bounds;
    mHasShadowCasterBounds = true;
}

void RenderingSystem::ApplyGeometryPass(ID3D12GraphicsCommandList* cmdList) const
{
    cmdList->SetGraphicsRootSignature(mGeometryRootSignature.Get());
    cmdList->SetPipelineState(mGeometryPSO.Get());
}

void RenderingSystem::ApplyTessellationPass(ID3D12GraphicsCommandList* cmdList) const
{
    cmdList->SetGraphicsRootSignature(mTessellationRootSignature.Get());
    cmdList->SetPipelineState(mTessBaked ? mTessBakedPSO.Get() : mTessellationPSO.Get());
}

void RenderingSystem::ApplyTessellationCapture(ID3D12GraphicsCommandList* cmdList) const
{
    cmdList->SetGraphicsRootSignature(mTessellationRootSignature.Get());
    cmdList->SetPipelineState(mTessCapturePSO.Get());
}

void RenderingSystem::ApplyShadowPass(ID3D12GraphicsCommandList* cmdList) const
{
    cmdList->SetGraphicsRootSignature(mShadowRootSignature.Get());
    cmdList->SetPipelineState(mShadowPSO.Get());
}

void RenderingSystem::BeginShadowPass(ID3D12GraphicsCommandList* cmdList)
{
    if (mShadowShaderRead)
    {
        auto barrier = CD3DX12_RESOURCE_BARRIER::Transition(
            mShadowMaps.Get(),
            D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
            D3D12_RESOURCE_STATE_DEPTH_WRITE);
        cmdList->ResourceBarrier(1, &barrier);
        mShadowShaderRead = false;
    }
}

void RenderingSystem::EndShadowPass(ID3D12GraphicsCommandList* cmdList)
{
    auto barrier = CD3DX12_RESOURCE_BARRIER::Transition(
        mShadowMaps.Get(),
        D3D12_RESOURCE_STATE_DEPTH_WRITE,
        D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    cmdList->ResourceBarrier(1, &barrier);
    mShadowShaderRead = true;
}

void RenderingSystem::SetShadowCascadeTarget(ID3D12GraphicsCommandList* cmdList, UINT cascadeIndex) const
{
    cmdList->RSSetViewports(1, &mShadowViewport);
    cmdList->RSSetScissorRects(1, &mShadowScissor);
    cmdList->OMSetRenderTargets(0, nullptr, FALSE, &mShadowDsv[cascadeIndex]);
    cmdList->ClearDepthStencilView(mShadowDsv[cascadeIndex], D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, nullptr);

    mCurrentShadowCascade = cascadeIndex;
    cmdList->SetGraphicsRootConstantBufferView(1, GetShadowPassCBAddress(cascadeIndex));
}

D3D12_GPU_VIRTUAL_ADDRESS RenderingSystem::GetShadowPassCBAddress(UINT cascadeIndex) const
{
    const UINT cbSize = d3dUtil::CalcConstantBufferByteSize(sizeof(ShadowPassConstants));
    return mShadowPassCB->Resource()->GetGPUVirtualAddress() + (UINT64)cascadeIndex * cbSize;
}

XMMATRIX RenderingSystem::GetCascadeView(UINT cascadeIndex) const
{
    return XMLoadFloat4x4(&mCascadeView[cascadeIndex]);
}

XMMATRIX RenderingSystem::GetCascadeProj(UINT cascadeIndex) const
{
    return XMLoadFloat4x4(&mCascadeProj[cascadeIndex]);
}

void RenderingSystem::DrawDeferredLighting(
    ID3D12GraphicsCommandList* cmdList,
    const D3D12_VIEWPORT& viewport,
    const D3D12_RECT& scissor)
{
    if (!mSceneColor)
        return;

    if (mShadowMode == ShadowRenderMode::SoftRt && mRtReady && mRtPSO)
        DrawRtVisibility(cmdList, viewport, scissor);

    if (mSceneState != D3D12_RESOURCE_STATE_RENDER_TARGET)
    {
        cmdList->ResourceBarrier(1, &CD3DX12_RESOURCE_BARRIER::Transition(
            mSceneColor.Get(), mSceneState, D3D12_RESOURCE_STATE_RENDER_TARGET));
        mSceneState = D3D12_RESOURCE_STATE_RENDER_TARGET;
    }

    cmdList->SetGraphicsRootSignature(mLightingRootSignature.Get());
    cmdList->SetPipelineState(mLightingPSO.Get());

    ID3D12DescriptorHeap* heaps[] = { mLightingSrvHeap.Get() };
    cmdList->SetDescriptorHeaps(1, heaps);

    cmdList->SetGraphicsRootConstantBufferView(0, mLightingCB->Resource()->GetGPUVirtualAddress());
    cmdList->SetGraphicsRootDescriptorTable(1, mLightingSrvHeap->GetGPUDescriptorHandleForHeapStart());

    cmdList->RSSetViewports(1, &viewport);
    cmdList->RSSetScissorRects(1, &scissor);

    float black[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
    cmdList->OMSetRenderTargets(1, &mSceneRtv, false, nullptr);
    cmdList->ClearRenderTargetView(mSceneRtv, black, 0, nullptr);

    DrawFullscreenTriangle(cmdList);

    cmdList->ResourceBarrier(1, &CD3DX12_RESOURCE_BARRIER::Transition(
        mSceneColor.Get(), mSceneState, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE));
    mSceneState = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
}

void RenderingSystem::DrawFullscreenTriangle(ID3D12GraphicsCommandList* cmdList) const
{
    cmdList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    cmdList->DrawInstanced(3, 1, 0, 0);
}

void RenderingSystem::DrawPostProcess(
    ID3D12GraphicsCommandList* cmdList,
    D3D12_CPU_DESCRIPTOR_HANDLE backBufferRtv,
    const D3D12_VIEWPORT& viewport,
    const D3D12_RECT& scissor)
{
    if (!mSceneColor || !mPostPSO)
        return;

    PostProcessConstants pc{};
    pc.CameraWorld = XMFLOAT3(mLightingCpu.CameraWorld.x, mLightingCpu.CameraWorld.y, mLightingCpu.CameraWorld.z);
    FillAtmosphereConstants(pc);
    pc.BloomThreshold = Config::BloomThreshold;
    pc.BloomIntensity = Config::BloomIntensity;
    pc.InvScreenSize = XMFLOAT2(
        mSceneWidth > 0 ? 1.0f / (float)mSceneWidth : 0.0f,
        mSceneHeight > 0 ? 1.0f / (float)mSceneHeight : 0.0f);
    pc.EdgeStrength = mEdgeEnabled ? Config::EdgeStrength : 0.0f;
    pc.Fisheye = mFisheyeEnabled ? 1.0f : 0.0f;
    pc.ShowVelocity = mShowVelocity ? 1.0f : 0.0f;
    pc.VelocityScale = 40.0f;
    pc.InvViewProj = mLightingCpu.InvViewProj;
    mPostCB->CopyData(0, pc);

    cmdList->SetGraphicsRootSignature(mPostRootSignature.Get());
    cmdList->SetPipelineState(mPostPSO.Get());

    ID3D12DescriptorHeap* heaps[] = { mPostSrvHeap.Get() };
    cmdList->SetDescriptorHeaps(1, heaps);

    if (mPostSrvHeap && mDevice)
    {
        UINT inc = mDevice->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        CD3DX12_CPU_DESCRIPTOR_HANDLE cpu(mPostSrvHeap->GetCPUDescriptorHandleForHeapStart());
        D3D12_SHADER_RESOURCE_VIEW_DESC srv = {};
        srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        srv.Texture2D.MipLevels = 1;
        srv.Format = SceneFormat;
        ID3D12Resource* sceneSrc = mSceneColor.Get();
        if (mTaaResolved && mHistory[mTaaRead])
            sceneSrc = mHistory[mTaaRead].Get();
        mDevice->CreateShaderResourceView(sceneSrc, &srv, cpu);
        if (mVelocity)
        {
            cpu = mPostSrvHeap->GetCPUDescriptorHandleForHeapStart();
            cpu.Offset(4, inc);
            srv.Format = DXGI_FORMAT_R16G16_FLOAT;
            mDevice->CreateShaderResourceView(mVelocity.Get(), &srv, cpu);
        }
    }

    cmdList->SetGraphicsRootConstantBufferView(0, mPostCB->Resource()->GetGPUVirtualAddress());
    cmdList->SetGraphicsRootDescriptorTable(1, mPostSrvHeap->GetGPUDescriptorHandleForHeapStart());

    cmdList->RSSetViewports(1, &viewport);
    cmdList->RSSetScissorRects(1, &scissor);

    float black[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
    cmdList->OMSetRenderTargets(1, &backBufferRtv, false, nullptr);
    cmdList->ClearRenderTargetView(backBufferRtv, black, 0, nullptr);

    DrawFullscreenTriangle(cmdList);
}

void RenderingSystem::BuildGeometryPass(ID3D12Device* device)
{
    ComPtr<ID3DBlob> errors;

    HRESULT hr = D3DCompileFromFile(L"Shaders\\gbuffer.hlsl", nullptr, D3D_COMPILE_STANDARD_FILE_INCLUDE,
        "VS", "vs_5_0", CompileFlags(), 0, &mGeometryVs, &errors);
    if (FAILED(hr))
    {
        if (errors)
            OutputDebugStringA((char*)errors->GetBufferPointer());
        ThrowIfFailed(hr);
    }

    hr = D3DCompileFromFile(L"Shaders\\gbuffer.hlsl", nullptr, D3D_COMPILE_STANDARD_FILE_INCLUDE,
        "PS", "ps_5_0", CompileFlags(), 0, &mGeometryPs, &errors);
    if (FAILED(hr))
    {
        if (errors)
            OutputDebugStringA((char*)errors->GetBufferPointer());
        ThrowIfFailed(hr);
    }

    CD3DX12_ROOT_PARAMETER slotRootParameter[2];
    slotRootParameter[0].InitAsConstantBufferView(0);
    slotRootParameter[1].InitAsDescriptorTable(1, &CD3DX12_DESCRIPTOR_RANGE(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0));

    CD3DX12_STATIC_SAMPLER_DESC samplerDesc(
        0,
        D3D12_FILTER_MIN_MAG_MIP_LINEAR,
        D3D12_TEXTURE_ADDRESS_MODE_WRAP,
        D3D12_TEXTURE_ADDRESS_MODE_WRAP,
        D3D12_TEXTURE_ADDRESS_MODE_WRAP,
        0.0f,
        1,
        D3D12_COMPARISON_FUNC_ALWAYS,
        D3D12_STATIC_BORDER_COLOR_OPAQUE_WHITE,
        0.0f,
        D3D12_FLOAT32_MAX,
        D3D12_SHADER_VISIBILITY_PIXEL,
        0);

    CD3DX12_ROOT_SIGNATURE_DESC rootSigDesc(2, slotRootParameter, 1, &samplerDesc,
        D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT);

    ComPtr<ID3DBlob> serializedRootSig;
    ComPtr<ID3DBlob> errorBlob;
    ThrowIfFailed(D3D12SerializeRootSignature(&rootSigDesc, D3D_ROOT_SIGNATURE_VERSION_1,
        serializedRootSig.GetAddressOf(), errorBlob.GetAddressOf()));
    ThrowIfFailed(device->CreateRootSignature(0, serializedRootSig->GetBufferPointer(),
        serializedRootSig->GetBufferSize(), IID_PPV_ARGS(&mGeometryRootSignature)));

    mGeometryInputLayout =
    {
        { "POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
        { "NORMAL", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 12, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
        { "TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 24, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
    };

    D3D12_GRAPHICS_PIPELINE_STATE_DESC psoDesc = {};
    psoDesc.InputLayout = { mGeometryInputLayout.data(), (UINT)mGeometryInputLayout.size() };
    psoDesc.pRootSignature = mGeometryRootSignature.Get();
    psoDesc.VS = { reinterpret_cast<BYTE*>(mGeometryVs->GetBufferPointer()), mGeometryVs->GetBufferSize() };
    psoDesc.PS = { reinterpret_cast<BYTE*>(mGeometryPs->GetBufferPointer()), mGeometryPs->GetBufferSize() };
    psoDesc.RasterizerState = CD3DX12_RASTERIZER_DESC(D3D12_DEFAULT);
    psoDesc.BlendState = CD3DX12_BLEND_DESC(D3D12_DEFAULT);
    psoDesc.DepthStencilState = CD3DX12_DEPTH_STENCIL_DESC(D3D12_DEFAULT);
    psoDesc.SampleMask = UINT_MAX;
    psoDesc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    psoDesc.NumRenderTargets = GBuffer::ColorTargetCount;
    psoDesc.RTVFormats[0] = GBuffer::AlbedoFormat;
    psoDesc.RTVFormats[1] = GBuffer::NormalFormat;
    psoDesc.DSVFormat = GBuffer::DepthFormat;
    psoDesc.SampleDesc.Count = 1;
    psoDesc.SampleDesc.Quality = 0;

    ThrowIfFailed(device->CreateGraphicsPipelineState(&psoDesc, IID_PPV_ARGS(&mGeometryPSO)));
}

void RenderingSystem::BuildTessellationPass(ID3D12Device* device)
{
    ComPtr<ID3DBlob> errors;

    auto Compile = [&](const char* entry, const char* target, ComPtr<ID3DBlob>& out)
    {
        errors.Reset();
        HRESULT hr = D3DCompileFromFile(L"Shaders\\tessellation.hlsl", nullptr, D3D_COMPILE_STANDARD_FILE_INCLUDE,
            entry, target, CompileFlags(), 0, &out, &errors);
        if (FAILED(hr))
        {
            if (errors)
                OutputDebugStringA((char*)errors->GetBufferPointer());
            ThrowIfFailed(hr);
        }
    };

    Compile("VS", "vs_5_0", mTessVs);
    Compile("HS", "hs_5_0", mTessHs);
    Compile("DS", "ds_5_0", mTessDs);
    Compile("PS", "ps_5_0", mTessPs);
    Compile("VSBaked", "vs_5_0", mTessBakedVs);
    Compile("VSBake", "vs_5_0", mTessBakeVs);
    Compile("HSBake", "hs_5_0", mTessBakeHs);
    Compile("DSBake", "ds_5_0", mTessBakeDs);
    Compile("GSBake", "gs_5_0", mTessBakeGs);

    CD3DX12_DESCRIPTOR_RANGE srvRange(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 3, 0);

    CD3DX12_ROOT_PARAMETER slotRootParameter[2];
    slotRootParameter[0].InitAsConstantBufferView(0);
    slotRootParameter[1].InitAsDescriptorTable(1, &srvRange);

    CD3DX12_STATIC_SAMPLER_DESC samplerDesc(
        0,
        D3D12_FILTER_MIN_MAG_MIP_LINEAR,
        D3D12_TEXTURE_ADDRESS_MODE_WRAP,
        D3D12_TEXTURE_ADDRESS_MODE_WRAP,
        D3D12_TEXTURE_ADDRESS_MODE_WRAP,
        0.0f,
        1,
        D3D12_COMPARISON_FUNC_ALWAYS,
        D3D12_STATIC_BORDER_COLOR_OPAQUE_WHITE,
        0.0f,
        D3D12_FLOAT32_MAX,
        D3D12_SHADER_VISIBILITY_ALL,
        0);

    CD3DX12_ROOT_SIGNATURE_DESC rootSigDesc(2, slotRootParameter, 1, &samplerDesc,
        D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT |
        D3D12_ROOT_SIGNATURE_FLAG_ALLOW_STREAM_OUTPUT);

    ComPtr<ID3DBlob> serializedRootSig;
    ComPtr<ID3DBlob> errorBlob;
    ThrowIfFailed(D3D12SerializeRootSignature(&rootSigDesc, D3D_ROOT_SIGNATURE_VERSION_1,
        serializedRootSig.GetAddressOf(), errorBlob.GetAddressOf()));
    ThrowIfFailed(device->CreateRootSignature(0, serializedRootSig->GetBufferPointer(),
        serializedRootSig->GetBufferSize(), IID_PPV_ARGS(&mTessellationRootSignature)));

    mTessellationInputLayout =
    {
        { "POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
        { "NORMAL", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 12, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
        { "TANGENT", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 24, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
        { "TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 36, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
    };

    D3D12_GRAPHICS_PIPELINE_STATE_DESC psoDesc = {};
    psoDesc.InputLayout = { mTessellationInputLayout.data(), (UINT)mTessellationInputLayout.size() };
    psoDesc.pRootSignature = mTessellationRootSignature.Get();
    psoDesc.VS = { reinterpret_cast<BYTE*>(mTessVs->GetBufferPointer()), mTessVs->GetBufferSize() };
    psoDesc.HS = { reinterpret_cast<BYTE*>(mTessHs->GetBufferPointer()), mTessHs->GetBufferSize() };
    psoDesc.DS = { reinterpret_cast<BYTE*>(mTessDs->GetBufferPointer()), mTessDs->GetBufferSize() };
    psoDesc.PS = { reinterpret_cast<BYTE*>(mTessPs->GetBufferPointer()), mTessPs->GetBufferSize() };
    psoDesc.RasterizerState = CD3DX12_RASTERIZER_DESC(D3D12_DEFAULT);
    psoDesc.BlendState = CD3DX12_BLEND_DESC(D3D12_DEFAULT);
    psoDesc.DepthStencilState = CD3DX12_DEPTH_STENCIL_DESC(D3D12_DEFAULT);
    psoDesc.SampleMask = UINT_MAX;
    psoDesc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_PATCH;
    psoDesc.NumRenderTargets = GBuffer::ColorTargetCount;
    psoDesc.RTVFormats[0] = GBuffer::AlbedoFormat;
    psoDesc.RTVFormats[1] = GBuffer::NormalFormat;
    psoDesc.DSVFormat = GBuffer::DepthFormat;
    psoDesc.SampleDesc.Count = 1;
    psoDesc.SampleDesc.Quality = 0;

    ThrowIfFailed(device->CreateGraphicsPipelineState(&psoDesc, IID_PPV_ARGS(&mTessellationPSO)));

    psoDesc.VS = { reinterpret_cast<BYTE*>(mTessBakedVs->GetBufferPointer()), mTessBakedVs->GetBufferSize() };
    psoDesc.HS = { nullptr, 0 };
    psoDesc.DS = { nullptr, 0 };
    psoDesc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    ThrowIfFailed(device->CreateGraphicsPipelineState(&psoDesc, IID_PPV_ARGS(&mTessBakedPSO)));

    D3D12_SO_DECLARATION_ENTRY soDecl[] =
    {
        { 0, "POSITION", 0, 0, 3, 0 },
        { 0, "NORMAL", 0, 0, 3, 0 },
        { 0, "TANGENT", 0, 0, 3, 0 },
        { 0, "TEXCOORD", 0, 0, 2, 0 },
    };
    UINT soStride = sizeof(TessVertex);

    D3D12_STREAM_OUTPUT_DESC soDesc = {};
    soDesc.pSODeclaration = soDecl;
    soDesc.NumEntries = _countof(soDecl);
    soDesc.pBufferStrides = &soStride;
    soDesc.NumStrides = 1;
    soDesc.RasterizedStream = 0xffffffffu;

    D3D12_GRAPHICS_PIPELINE_STATE_DESC captureDesc = {};
    captureDesc.InputLayout = { mTessellationInputLayout.data(), (UINT)mTessellationInputLayout.size() };
    captureDesc.pRootSignature = mTessellationRootSignature.Get();
    captureDesc.VS = { reinterpret_cast<BYTE*>(mTessBakeVs->GetBufferPointer()), mTessBakeVs->GetBufferSize() };
    captureDesc.HS = { reinterpret_cast<BYTE*>(mTessBakeHs->GetBufferPointer()), mTessBakeHs->GetBufferSize() };
    captureDesc.DS = { reinterpret_cast<BYTE*>(mTessBakeDs->GetBufferPointer()), mTessBakeDs->GetBufferSize() };
    captureDesc.GS = { reinterpret_cast<BYTE*>(mTessBakeGs->GetBufferPointer()), mTessBakeGs->GetBufferSize() };
    captureDesc.StreamOutput = soDesc;
    captureDesc.RasterizerState = CD3DX12_RASTERIZER_DESC(D3D12_DEFAULT);
    captureDesc.BlendState = CD3DX12_BLEND_DESC(D3D12_DEFAULT);
    captureDesc.DepthStencilState = CD3DX12_DEPTH_STENCIL_DESC(D3D12_DEFAULT);
    captureDesc.DepthStencilState.DepthEnable = FALSE;
    captureDesc.DepthStencilState.StencilEnable = FALSE;
    captureDesc.SampleMask = UINT_MAX;
    captureDesc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_PATCH;
    captureDesc.NumRenderTargets = 0;
    captureDesc.DSVFormat = DXGI_FORMAT_UNKNOWN;
    captureDesc.SampleDesc.Count = 1;
    captureDesc.SampleDesc.Quality = 0;
    ThrowIfFailed(device->CreateGraphicsPipelineState(&captureDesc, IID_PPV_ARGS(&mTessCapturePSO)));
}

void RenderingSystem::CreateShadowMaps(ID3D12Device* device)
{
    const UINT size = Config::ShadowMapSize;
    const UINT cascades = (UINT)Config::ShadowCascadeCount;

    mShadowViewport = { 0.0f, 0.0f, (float)size, (float)size, 0.0f, 1.0f };
    mShadowScissor = { 0, 0, (LONG)size, (LONG)size };

    D3D12_RESOURCE_DESC desc = {};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width = size;
    desc.Height = size;
    desc.DepthOrArraySize = (UINT16)cascades;
    desc.MipLevels = 1;
    desc.Format = DXGI_FORMAT_R32_TYPELESS;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;

    D3D12_CLEAR_VALUE clear = {};
    clear.Format = DXGI_FORMAT_D32_FLOAT;
    clear.DepthStencil.Depth = 1.0f;
    clear.DepthStencil.Stencil = 0;

    ThrowIfFailed(device->CreateCommittedResource(
        &CD3DX12_HEAP_PROPERTIES(D3D12_HEAP_TYPE_DEFAULT),
        D3D12_HEAP_FLAG_NONE,
        &desc,
        D3D12_RESOURCE_STATE_DEPTH_WRITE,
        &clear,
        IID_PPV_ARGS(&mShadowMaps)));

    D3D12_DESCRIPTOR_HEAP_DESC dsvHeapDesc = {};
    dsvHeapDesc.NumDescriptors = cascades;
    dsvHeapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
    dsvHeapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
    ThrowIfFailed(device->CreateDescriptorHeap(&dsvHeapDesc, IID_PPV_ARGS(&mShadowDsvHeap)));

    UINT dsvInc = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_DSV);
    CD3DX12_CPU_DESCRIPTOR_HANDLE dsv(mShadowDsvHeap->GetCPUDescriptorHandleForHeapStart());

    for (UINT i = 0; i < cascades; ++i)
    {
        D3D12_DEPTH_STENCIL_VIEW_DESC dsvDesc = {};
        dsvDesc.Format = DXGI_FORMAT_D32_FLOAT;
        dsvDesc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DARRAY;
        dsvDesc.Texture2DArray.MipSlice = 0;
        dsvDesc.Texture2DArray.FirstArraySlice = i;
        dsvDesc.Texture2DArray.ArraySize = 1;
        mShadowDsv[i] = dsv;
        device->CreateDepthStencilView(mShadowMaps.Get(), &dsvDesc, dsv);
        dsv.Offset(1, dsvInc);
    }

    mShadowShaderRead = false;
}

void RenderingSystem::UpdateLightingSrvs(ID3D12Device* device)
{
    if (!mGBuffer.AlbedoResource() || !mShadowMaps)
        return;

    if (!mLightingSrvHeap || mLightingSrvHeap->GetDesc().NumDescriptors < 12)
    {
        mLightingSrvHeap.Reset();
        D3D12_DESCRIPTOR_HEAP_DESC heapDesc = {};
        heapDesc.NumDescriptors = 12;
        heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        heapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        ThrowIfFailed(device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&mLightingSrvHeap)));
    }

    UINT inc = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    CD3DX12_CPU_DESCRIPTOR_HANDLE cpu(mLightingSrvHeap->GetCPUDescriptorHandleForHeapStart());

    D3D12_SHADER_RESOURCE_VIEW_DESC srv = {};
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srv.Texture2D.MipLevels = 1;

    srv.Format = GBuffer::AlbedoFormat;
    device->CreateShaderResourceView(mGBuffer.AlbedoResource(), &srv, cpu);
    cpu.Offset(1, inc);

    srv.Format = GBuffer::NormalFormat;
    device->CreateShaderResourceView(mGBuffer.NormalResource(), &srv, cpu);
    cpu.Offset(1, inc);

    D3D12_SHADER_RESOURCE_VIEW_DESC depthSrv = {};
    depthSrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    depthSrv.Format = GBuffer::DepthSrvFormat;
    depthSrv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    depthSrv.Texture2D.MipLevels = 1;
    device->CreateShaderResourceView(mGBuffer.DepthResource(), &depthSrv, cpu);
    cpu.Offset(1, inc);

    D3D12_SHADER_RESOURCE_VIEW_DESC shadowSrv = {};
    shadowSrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    shadowSrv.Format = DXGI_FORMAT_R32_FLOAT;
    shadowSrv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
    shadowSrv.Texture2DArray.MostDetailedMip = 0;
    shadowSrv.Texture2DArray.MipLevels = 1;
    shadowSrv.Texture2DArray.FirstArraySlice = 0;
    shadowSrv.Texture2DArray.ArraySize = (UINT)Config::ShadowCascadeCount;
    shadowSrv.Texture2DArray.ResourceMinLODClamp = 0.0f;
    device->CreateShaderResourceView(mShadowMaps.Get(), &shadowSrv, cpu);

    if (mIbl.Irradiance() && mIbl.Prefilter() && mIbl.BrdfLut())
    {
        cpu.Offset(1, inc);
        D3D12_SHADER_RESOURCE_VIEW_DESC cube = {};
        cube.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        cube.Format = mIbl.Irradiance()->GetDesc().Format;
        if (cube.Format == DXGI_FORMAT_BC6H_TYPELESS)
            cube.Format = DXGI_FORMAT_BC6H_UF16;
        cube.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE;
        cube.TextureCube.MostDetailedMip = 0;
        cube.TextureCube.MipLevels = 1;
        cube.TextureCube.ResourceMinLODClamp = 0.0f;
        device->CreateShaderResourceView(mIbl.Irradiance(), &cube, cpu);

        cpu.Offset(1, inc);
        cube.Format = mIbl.Prefilter()->GetDesc().Format;
        if (cube.Format == DXGI_FORMAT_BC6H_TYPELESS)
            cube.Format = DXGI_FORMAT_BC6H_UF16;
        cube.TextureCube.MipLevels = mIbl.PrefilterMipCount();
        device->CreateShaderResourceView(mIbl.Prefilter(), &cube, cpu);

        cpu.Offset(1, inc);
        D3D12_SHADER_RESOURCE_VIEW_DESC lut = {};
        lut.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        lut.Format = mIbl.BrdfLut()->GetDesc().Format;
        lut.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        lut.Texture2D.MostDetailedMip = 0;
        lut.Texture2D.MipLevels = 1;
        lut.Texture2D.ResourceMinLODClamp = 0.0f;
        device->CreateShaderResourceView(mIbl.BrdfLut(), &lut, cpu);
    }

    CD3DX12_CPU_DESCRIPTOR_HANDLE tileCpu(mLightingSrvHeap->GetCPUDescriptorHandleForHeapStart());
    tileCpu.Offset(7, inc);
    for (int i = 0; i < 4; ++i)
    {
        if (!mCascadeTiles[i] || !mCascadeTiles[i]->GetResource())
        {
            tileCpu.Offset(1, inc);
            continue;
        }
        D3D12_SHADER_RESOURCE_VIEW_DESC tile = {};
        tile.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        tile.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        tile.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        tile.Texture2D.MostDetailedMip = 0;
        tile.Texture2D.MipLevels = 1;
        tile.Texture2D.ResourceMinLODClamp = 0.0f;
        device->CreateShaderResourceView(mCascadeTiles[i]->GetResource(), &tile, tileCpu);
        tileCpu.Offset(1, inc);
    }

    if (mRtFiltered)
    {
        CD3DX12_CPU_DESCRIPTOR_HANDLE rtCpu(mLightingSrvHeap->GetCPUDescriptorHandleForHeapStart());
        rtCpu.Offset(11, inc);
        D3D12_SHADER_RESOURCE_VIEW_DESC rtSrv = {};
        rtSrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        rtSrv.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        rtSrv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        rtSrv.Texture2D.MipLevels = 1;
        device->CreateShaderResourceView(mRtFiltered.Get(), &rtSrv, rtCpu);
    }
}

void RenderingSystem::UpdateShadowCascades(const Camera& camera)
{
    const int nCascades = Config::ShadowCascadeCount;
    const float nearZ = camera.GetNearZ();

    float casterRadius = Config::ShadowCasterDist;
    if (mHasShadowCasterBounds)
    {
        const XMFLOAT3 e = mShadowCasterBounds.Extents;
        casterRadius = (std::max)(e.x, (std::max)(e.y, e.z));
    }

    const float farZ = (std::max)(Config::ShadowDistance, casterRadius * 2.2f);

    float splits[5];
    splits[0] = nearZ;
    for (int i = 0; i < nCascades; ++i)
        splits[i + 1] = (std::max)(nearZ + 0.01f, farZ * Config::ShadowCascadeEnds[i]);
    mLightingCpu.CascadeSplits = XMFLOAT4(splits[1], splits[2], splits[3], splits[4]);

    XMVECTOR lightDir = XMVector3Normalize(XMLoadFloat3(reinterpret_cast<XMFLOAT3*>(&mLightingCpu.DirectionalDir)));
    XMVECTOR worldUp = XMVectorSet(0.0f, 0.0f, 1.0f, 0.0f);
    if (fabsf(XMVectorGetZ(XMVector3Dot(lightDir, worldUp))) > 0.9f)
        worldUp = XMVectorSet(1.0f, 0.0f, 0.0f, 0.0f);

    XMVECTOR camPos = camera.GetPosition();
    XMVECTOR camRight = camera.GetRight();
    XMVECTOR camUp = camera.GetUp();
    XMVECTOR camLook = camera.GetLook();
    float fovY = camera.GetFovY();
    float aspect = camera.GetAspect();
    float tanHalf = tanf(0.5f * fovY);

    XMVECTOR focus = camPos + camLook * (farZ * 0.3f);
    float lightPull = casterRadius * 2.5f + 200.0f;
    if (mHasShadowCasterBounds)
        focus = XMLoadFloat3(&mShadowCasterBounds.Center);
    XMMATRIX lightView = XMMatrixLookAtLH(focus - lightDir * lightPull, focus, worldUp);

    const float mapSize = (float)Config::ShadowMapSize;
    const float casterDist = casterRadius * 2.0f + 100.0f;

    for (int i = 0; i < nCascades; ++i)
    {
        float zn = splits[i];
        float zf = splits[i + 1];
        float ny = tanHalf * zn;
        float nx = ny * aspect;
        float fy = tanHalf * zf;
        float fx = fy * aspect;

        XMVECTOR corners[8];
        corners[0] = camPos + camLook * zn + camUp * ny - camRight * nx;
        corners[1] = camPos + camLook * zn + camUp * ny + camRight * nx;
        corners[2] = camPos + camLook * zn - camUp * ny - camRight * nx;
        corners[3] = camPos + camLook * zn - camUp * ny + camRight * nx;
        corners[4] = camPos + camLook * zf + camUp * fy - camRight * fx;
        corners[5] = camPos + camLook * zf + camUp * fy + camRight * fx;
        corners[6] = camPos + camLook * zf - camUp * fy - camRight * fx;
        corners[7] = camPos + camLook * zf - camUp * fy + camRight * fx;

        float minX = 1.0e8f, maxX = -1.0e8f;
        float minY = 1.0e8f, maxY = -1.0e8f;
        float minZ = 1.0e8f, maxZ = -1.0e8f;

        for (int c = 0; c < 8; ++c)
        {
            XMVECTOR pts[2] = { corners[c], corners[c] - lightDir * casterDist };
            for (int p = 0; p < 2; ++p)
            {
                XMFLOAT3 ls;
                XMStoreFloat3(&ls, XMVector3TransformCoord(pts[p], lightView));
                minX = (std::min)(minX, ls.x);
                maxX = (std::max)(maxX, ls.x);
                minY = (std::min)(minY, ls.y);
                maxY = (std::max)(maxY, ls.y);
                minZ = (std::min)(minZ, ls.z);
                maxZ = (std::max)(maxZ, ls.z);
            }
        }

        float pad = 8.0f + 8.0f * (maxX - minX) / mapSize;
        minX -= pad;
        maxX += pad;
        minY -= pad;
        maxY += pad;

        if (mHasShadowCasterBounds)
        {
            const XMFLOAT3 c = mShadowCasterBounds.Center;
            const XMFLOAT3 e = mShadowCasterBounds.Extents;
            for (int ix = 0; ix < 2; ++ix)
            {
                for (int iy = 0; iy < 2; ++iy)
                {
                    for (int iz = 0; iz < 2; ++iz)
                    {
                        XMVECTOR p = XMVectorSet(
                            c.x + (ix ? e.x : -e.x),
                            c.y + (iy ? e.y : -e.y),
                            c.z + (iz ? e.z : -e.z),
                            1.0f);
                        XMFLOAT3 ls;
                        XMStoreFloat3(&ls, XMVector3TransformCoord(p, lightView));
                        minZ = (std::min)(minZ, ls.z);
                        maxZ = (std::max)(maxZ, ls.z);
                    }
                }
            }
        }

        minZ = (std::max)(minZ - casterRadius * 0.02f, 0.05f);
        maxZ += casterRadius * 0.05f + 16.0f;

        float texelX = (maxX - minX) / mapSize;
        float texelY = (maxY - minY) / mapSize;
        minX = floorf(minX / texelX) * texelX;
        maxX = ceilf(maxX / texelX) * texelX;
        minY = floorf(minY / texelY) * texelY;
        maxY = ceilf(maxY / texelY) * texelY;

        XMMATRIX proj = XMMatrixOrthographicOffCenterLH(minX, maxX, minY, maxY, minZ, maxZ);
        XMMATRIX vp = lightView * proj;

        XMStoreFloat4x4(&mCascadeView[i], lightView);
        XMStoreFloat4x4(&mCascadeProj[i], proj);
        XMStoreFloat4x4(&mLightingCpu.CascadeViewProj[i], XMMatrixTranspose(vp));

        ShadowPassConstants pass{};
        XMStoreFloat4x4(&pass.LightViewProj, XMMatrixTranspose(vp));
        mShadowPassCB->CopyData(i, pass);
    }
}

void RenderingSystem::BuildShadowPass(ID3D12Device* device)
{
    ComPtr<ID3DBlob> errors;
    HRESULT hr = D3DCompileFromFile(L"Shaders\\shadow.hlsl", nullptr, D3D_COMPILE_STANDARD_FILE_INCLUDE,
        "VS", "vs_5_0", CompileFlags(), 0, &mShadowVs, &errors);
    if (FAILED(hr))
    {
        if (errors)
            OutputDebugStringA((char*)errors->GetBufferPointer());
        ThrowIfFailed(hr);
    }

    CD3DX12_ROOT_PARAMETER slotRootParameter[2];
    slotRootParameter[0].InitAsConstantBufferView(0);
    slotRootParameter[1].InitAsConstantBufferView(1);

    CD3DX12_ROOT_SIGNATURE_DESC rootSigDesc(2, slotRootParameter, 0, nullptr,
        D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT);

    ComPtr<ID3DBlob> serializedRootSig;
    ComPtr<ID3DBlob> errorBlob;
    ThrowIfFailed(D3D12SerializeRootSignature(&rootSigDesc, D3D_ROOT_SIGNATURE_VERSION_1,
        serializedRootSig.GetAddressOf(), errorBlob.GetAddressOf()));
    ThrowIfFailed(device->CreateRootSignature(0, serializedRootSig->GetBufferPointer(),
        serializedRootSig->GetBufferSize(), IID_PPV_ARGS(&mShadowRootSignature)));

    D3D12_INPUT_ELEMENT_DESC layout[] =
    {
        { "POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
    };

    D3D12_GRAPHICS_PIPELINE_STATE_DESC psoDesc = {};
    psoDesc.InputLayout = { layout, 1 };
    psoDesc.pRootSignature = mShadowRootSignature.Get();
    psoDesc.VS = { reinterpret_cast<BYTE*>(mShadowVs->GetBufferPointer()), mShadowVs->GetBufferSize() };
    psoDesc.PS = { nullptr, 0 };
    psoDesc.RasterizerState = CD3DX12_RASTERIZER_DESC(D3D12_DEFAULT);
    psoDesc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    psoDesc.RasterizerState.DepthBias = 0;
    psoDesc.RasterizerState.SlopeScaledDepthBias = 1.6f;
    psoDesc.RasterizerState.DepthBiasClamp = 0.0f;
    psoDesc.BlendState = CD3DX12_BLEND_DESC(D3D12_DEFAULT);
    psoDesc.DepthStencilState = CD3DX12_DEPTH_STENCIL_DESC(D3D12_DEFAULT);
    psoDesc.SampleMask = UINT_MAX;
    psoDesc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    psoDesc.NumRenderTargets = 0;
    psoDesc.RTVFormats[0] = DXGI_FORMAT_UNKNOWN;
    psoDesc.DSVFormat = DXGI_FORMAT_D32_FLOAT;
    psoDesc.SampleDesc.Count = 1;
    psoDesc.SampleDesc.Quality = 0;

    ThrowIfFailed(device->CreateGraphicsPipelineState(&psoDesc, IID_PPV_ARGS(&mShadowPSO)));
}

void RenderingSystem::BuildLightingPass(ID3D12Device* device)
{
    mLightingVs = CompileShaderFile(L"deferred_light.hlsl", "VSFullscreen", "vs_5_0");
    mLightingPs = CompileShaderFile(L"deferred_light.hlsl", "PS", "ps_5_0");

    CD3DX12_DESCRIPTOR_RANGE srvRange(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 12, 0);

    CD3DX12_ROOT_PARAMETER slotRootParameter[2];
    slotRootParameter[0].InitAsConstantBufferView(0);
    slotRootParameter[1].InitAsDescriptorTable(1, &srvRange);

    CD3DX12_STATIC_SAMPLER_DESC shadowSampler(
        0,
        D3D12_FILTER_COMPARISON_MIN_MAG_LINEAR_MIP_POINT,
        D3D12_TEXTURE_ADDRESS_MODE_BORDER,
        D3D12_TEXTURE_ADDRESS_MODE_BORDER,
        D3D12_TEXTURE_ADDRESS_MODE_BORDER,
        0.0f,
        1,
        D3D12_COMPARISON_FUNC_LESS_EQUAL,
        D3D12_STATIC_BORDER_COLOR_OPAQUE_WHITE,
        0.0f,
        D3D12_FLOAT32_MAX,
        D3D12_SHADER_VISIBILITY_PIXEL,
        0);

    CD3DX12_STATIC_SAMPLER_DESC mapSampler(
        1,
        D3D12_FILTER_MIN_MAG_MIP_LINEAR,
        D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
        D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
        D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
        0.0f,
        1,
        D3D12_COMPARISON_FUNC_NEVER,
        D3D12_STATIC_BORDER_COLOR_OPAQUE_WHITE,
        0.0f,
        D3D12_FLOAT32_MAX,
        D3D12_SHADER_VISIBILITY_PIXEL,
        0);

    CD3DX12_STATIC_SAMPLER_DESC iblSampler(
        2,
        D3D12_FILTER_MIN_MAG_MIP_LINEAR,
        D3D12_TEXTURE_ADDRESS_MODE_WRAP,
        D3D12_TEXTURE_ADDRESS_MODE_WRAP,
        D3D12_TEXTURE_ADDRESS_MODE_WRAP,
        0.0f,
        1,
        D3D12_COMPARISON_FUNC_NEVER,
        D3D12_STATIC_BORDER_COLOR_OPAQUE_WHITE,
        0.0f,
        D3D12_FLOAT32_MAX,
        D3D12_SHADER_VISIBILITY_PIXEL,
        0);

    CD3DX12_STATIC_SAMPLER_DESC samplers[3] = { shadowSampler, mapSampler, iblSampler };

    CD3DX12_ROOT_SIGNATURE_DESC rootSigDesc(2, slotRootParameter, 3, samplers,
        D3D12_ROOT_SIGNATURE_FLAG_NONE);

    ComPtr<ID3DBlob> serializedRootSig;
    ComPtr<ID3DBlob> errorBlob;
    ThrowIfFailed(D3D12SerializeRootSignature(&rootSigDesc, D3D_ROOT_SIGNATURE_VERSION_1,
        serializedRootSig.GetAddressOf(), errorBlob.GetAddressOf()));
    ThrowIfFailed(device->CreateRootSignature(0, serializedRootSig->GetBufferPointer(),
        serializedRootSig->GetBufferSize(), IID_PPV_ARGS(&mLightingRootSignature)));

    D3D12_GRAPHICS_PIPELINE_STATE_DESC psoDesc = {};
    psoDesc.InputLayout = { nullptr, 0 };
    psoDesc.pRootSignature = mLightingRootSignature.Get();
    psoDesc.VS = { reinterpret_cast<BYTE*>(mLightingVs->GetBufferPointer()), mLightingVs->GetBufferSize() };
    psoDesc.PS = { reinterpret_cast<BYTE*>(mLightingPs->GetBufferPointer()), mLightingPs->GetBufferSize() };
    psoDesc.RasterizerState = CD3DX12_RASTERIZER_DESC(D3D12_DEFAULT);
    psoDesc.BlendState = CD3DX12_BLEND_DESC(D3D12_DEFAULT);
    psoDesc.DepthStencilState.DepthEnable = false;
    psoDesc.DepthStencilState.StencilEnable = false;
    psoDesc.SampleMask = UINT_MAX;
    psoDesc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    psoDesc.NumRenderTargets = 1;
    psoDesc.RTVFormats[0] = SceneFormat;
    psoDesc.DSVFormat = DXGI_FORMAT_UNKNOWN;
    psoDesc.SampleDesc.Count = 1;
    psoDesc.SampleDesc.Quality = 0;

    ThrowIfFailed(device->CreateGraphicsPipelineState(&psoDesc, IID_PPV_ARGS(&mLightingPSO)));
}

void RenderingSystem::CreateSceneTarget(ID3D12Device* device, UINT width, UINT height)
{
    if (width == 0 || height == 0)
        return;

    mSceneColor.Reset();
    mSceneRtvHeap.Reset();
    mSceneWidth = width;
    mSceneHeight = height;

    D3D12_RESOURCE_DESC desc = {};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width = width;
    desc.Height = height;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.Format = SceneFormat;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;

    D3D12_CLEAR_VALUE clear = {};
    clear.Format = SceneFormat;
    clear.Color[3] = 1.0f;

    ThrowIfFailed(device->CreateCommittedResource(
        &CD3DX12_HEAP_PROPERTIES(D3D12_HEAP_TYPE_DEFAULT),
        D3D12_HEAP_FLAG_NONE,
        &desc,
        D3D12_RESOURCE_STATE_RENDER_TARGET,
        &clear,
        IID_PPV_ARGS(&mSceneColor)));
    mSceneState = D3D12_RESOURCE_STATE_RENDER_TARGET;

    D3D12_DESCRIPTOR_HEAP_DESC rtvHeapDesc = {};
    rtvHeapDesc.NumDescriptors = 1;
    rtvHeapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    ThrowIfFailed(device->CreateDescriptorHeap(&rtvHeapDesc, IID_PPV_ARGS(&mSceneRtvHeap)));
    mSceneRtv = mSceneRtvHeap->GetCPUDescriptorHandleForHeapStart();
    device->CreateRenderTargetView(mSceneColor.Get(), nullptr, mSceneRtv);
    CreateTaaTargets(device, width, height);
}

void RenderingSystem::UpdatePostSrvs(ID3D12Device* device)
{
    if (!mGBuffer.AlbedoResource() || !mSceneColor)
        return;

    if (!mPostSrvHeap)
    {
        D3D12_DESCRIPTOR_HEAP_DESC heapDesc = {};
        heapDesc.NumDescriptors = 5;
        heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        heapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        ThrowIfFailed(device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&mPostSrvHeap)));
    }

    UINT inc = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    CD3DX12_CPU_DESCRIPTOR_HANDLE cpu(mPostSrvHeap->GetCPUDescriptorHandleForHeapStart());

    D3D12_SHADER_RESOURCE_VIEW_DESC srv = {};
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srv.Texture2D.MipLevels = 1;

    srv.Format = SceneFormat;
    device->CreateShaderResourceView(mSceneColor.Get(), &srv, cpu);
    cpu.Offset(1, inc);

    srv.Format = GBuffer::AlbedoFormat;
    device->CreateShaderResourceView(mGBuffer.AlbedoResource(), &srv, cpu);
    cpu.Offset(1, inc);

    srv.Format = GBuffer::NormalFormat;
    device->CreateShaderResourceView(mGBuffer.NormalResource(), &srv, cpu);
    cpu.Offset(1, inc);

    D3D12_SHADER_RESOURCE_VIEW_DESC depthSrv = {};
    depthSrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    depthSrv.Format = GBuffer::DepthSrvFormat;
    depthSrv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    depthSrv.Texture2D.MipLevels = 1;
    device->CreateShaderResourceView(mGBuffer.DepthResource(), &depthSrv, cpu);
    cpu.Offset(1, inc);

    if (mVelocity)
    {
        srv.Format = DXGI_FORMAT_R16G16_FLOAT;
        device->CreateShaderResourceView(mVelocity.Get(), &srv, cpu);
    }
}

void RenderingSystem::BuildPostPass(ID3D12Device* device)
{
    mPostVs = CompileShaderFile(L"postprocess.hlsl", "VSFullscreen", "vs_5_0");
    mPostPs = CompileShaderFile(L"postprocess.hlsl", "PS", "ps_5_0");

    CD3DX12_DESCRIPTOR_RANGE srvRange(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 5, 0);
    CD3DX12_ROOT_PARAMETER slot[2];
    slot[0].InitAsConstantBufferView(0);
    slot[1].InitAsDescriptorTable(1, &srvRange);

    CD3DX12_STATIC_SAMPLER_DESC linearClamp(
        0,
        D3D12_FILTER_MIN_MAG_MIP_LINEAR,
        D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
        D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
        D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
        0.0f,
        1,
        D3D12_COMPARISON_FUNC_ALWAYS,
        D3D12_STATIC_BORDER_COLOR_OPAQUE_WHITE,
        0.0f,
        D3D12_FLOAT32_MAX,
        D3D12_SHADER_VISIBILITY_PIXEL,
        0);

    CD3DX12_STATIC_SAMPLER_DESC pointClamp(
        1,
        D3D12_FILTER_MIN_MAG_MIP_POINT,
        D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
        D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
        D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
        0.0f,
        1,
        D3D12_COMPARISON_FUNC_NEVER,
        D3D12_STATIC_BORDER_COLOR_OPAQUE_WHITE,
        0.0f,
        D3D12_FLOAT32_MAX,
        D3D12_SHADER_VISIBILITY_PIXEL,
        0);

    CD3DX12_STATIC_SAMPLER_DESC samplers[2] = { linearClamp, pointClamp };
    CD3DX12_ROOT_SIGNATURE_DESC rootSigDesc(2, slot, 2, samplers, D3D12_ROOT_SIGNATURE_FLAG_NONE);

    ComPtr<ID3DBlob> serializedRootSig;
    ComPtr<ID3DBlob> errorBlob;
    ThrowIfFailed(D3D12SerializeRootSignature(&rootSigDesc, D3D_ROOT_SIGNATURE_VERSION_1,
        serializedRootSig.GetAddressOf(), errorBlob.GetAddressOf()));
    ThrowIfFailed(device->CreateRootSignature(0, serializedRootSig->GetBufferPointer(),
        serializedRootSig->GetBufferSize(), IID_PPV_ARGS(&mPostRootSignature)));

    D3D12_GRAPHICS_PIPELINE_STATE_DESC psoDesc = {};
    psoDesc.InputLayout = { nullptr, 0 };
    psoDesc.pRootSignature = mPostRootSignature.Get();
    psoDesc.VS = { reinterpret_cast<BYTE*>(mPostVs->GetBufferPointer()), mPostVs->GetBufferSize() };
    psoDesc.PS = { reinterpret_cast<BYTE*>(mPostPs->GetBufferPointer()), mPostPs->GetBufferSize() };
    psoDesc.RasterizerState = CD3DX12_RASTERIZER_DESC(D3D12_DEFAULT);
    psoDesc.BlendState = CD3DX12_BLEND_DESC(D3D12_DEFAULT);
    psoDesc.DepthStencilState.DepthEnable = false;
    psoDesc.DepthStencilState.StencilEnable = false;
    psoDesc.SampleMask = UINT_MAX;
    psoDesc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    psoDesc.NumRenderTargets = 1;
    psoDesc.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
    psoDesc.DSVFormat = DXGI_FORMAT_UNKNOWN;
    psoDesc.SampleDesc.Count = 1;
    psoDesc.SampleDesc.Quality = 0;
    ThrowIfFailed(device->CreateGraphicsPipelineState(&psoDesc, IID_PPV_ARGS(&mPostPSO)));
}

void RenderingSystem::ToggleTaa()
{
    mTaaEnabled = !mTaaEnabled;
    InvalidateTaaHistory();
}

void RenderingSystem::FillAtmosphereConstants(PostProcessConstants& pc) const
{
    pc.AtmEnable = mAtmosphereEnabled ? 1.0f : 0.0f;
    pc.AtmObject = mObjectAtmosphereEnabled ? 1.0f : 0.0f;
    pc.MieG = Config::AtmMieG;
    pc.AtmOpticalHeight = Config::AtmOpticalHeight;

    XMVECTOR lightDir = XMLoadFloat4(&mLightingCpu.DirectionalDir);
    XMVECTOR sun = XMVector3Normalize(XMVectorNegate(lightDir));
    XMStoreFloat3(&pc.SunDir, sun);

    const float rs = mRayleighScale;
    const float ms = mMieScale;
    pc.BetaR = XMFLOAT3(
        Config::AtmBaseRayleighR * rs,
        Config::AtmBaseRayleighG * rs,
        Config::AtmBaseRayleighB * rs);
    const float bm = Config::AtmBaseMie * ms;
    pc.BetaM = XMFLOAT3(bm, bm, bm);

    pc.SunColor = XMFLOAT3(
        mLightingCpu.DirectionalColor.x,
        mLightingCpu.DirectionalColor.y,
        mLightingCpu.DirectionalColor.z);
    pc.SunIntensity = mLightingCpu.DirectionalColor.w;
}

void RenderingSystem::SetAtmospherePresetClean()
{
    mDirtyAtmospherePreset = false;
    mRayleighScale = 1.0f;
    mMieScale = Config::AtmCleanMieScale;
}

void RenderingSystem::SetAtmospherePresetDirty()
{
    mDirtyAtmospherePreset = true;
    mRayleighScale = 1.0f;
    mMieScale = Config::AtmDirtyMieScale;
}

void RenderingSystem::AdjustRayleighScale(float delta)
{
    mRayleighScale = (std::max)(0.15f, (std::min)(4.0f, mRayleighScale + delta));
}

void RenderingSystem::AdjustMieScale(float delta)
{
    mMieScale = (std::max)(0.05f, (std::min)(8.0f, mMieScale + delta));
}

void RenderingSystem::ApplySunFromArcAngle()
{
    const float el = mSunArcAngle;
    const float c = cosf(el);
    const float s = sinf(el);
    XMVECTOR dir = XMVector3Normalize(XMVectorSet(c * 0.88f, -s, c * 0.28f, 0.0f));
    XMStoreFloat3(reinterpret_cast<XMFLOAT3*>(&mLightingCpu.DirectionalDir), dir);
    mLightingCpu.DirectionalDir.w = 0.0f;

    const float up = s;
    const float dayAmt = (std::max)(0.0f, (std::min)(1.0f, up * 5.5f));
    const float twiAmt = (std::max)(0.0f, 1.0f - (std::min)(1.0f, fabsf(up) * 4.8f)) * (1.0f - dayAmt * 0.82f);

    float intensity = 0.0f;
    float r = 0.0f;
    float g = 0.0f;
    float b = 0.0f;
    if (up < -0.05f)
    {
        intensity = 0.032f;
        r = 0.13f;
        g = 0.17f;
        b = 0.30f;
    }
    else if (up < 0.17f)
    {
        const float t = up / 0.17f;
        intensity = 0.06f + t * 3.0f + twiAmt * 1.8f;
        r = 0.32f + t * 0.68f;
        g = 0.34f + t * 0.18f;
        b = 0.50f - t * 0.32f;
    }
    else if (up < 0.58f)
    {
        const float t = (up - 0.17f) / 0.41f;
        intensity = 3.2f + t * 4.2f;
        r = 1.0f;
        g = 0.72f + t * 0.24f;
        b = 0.22f + t * 0.68f;
    }
    else
    {
        const float t = (std::min)(1.0f, (up - 0.58f) / 0.42f);
        intensity = 7.0f + t * 1.2f;
        r = 1.0f;
        g = 0.97f;
        b = 0.92f;
    }

    mLightingCpu.DirectionalColor = { r, g, b, intensity };

    float amb = up < -0.05f ? 0.025f : 0.035f + dayAmt * 0.12f + twiAmt * 0.07f;
    const float ambB = amb * (up < 0.0f ? 1.38f : 1.1f);
    mLightingCpu.AmbientColor = { amb, amb, ambB, 1.0f };
}

void RenderingSystem::AdjustSunArcAngle(float delta)
{
    mSunArcAngle += delta;
    const float twoPi = 6.283185307f;
    if (mSunArcAngle >= twoPi)
        mSunArcAngle -= twoPi;
    else if (mSunArcAngle < 0.0f)
        mSunArcAngle += twoPi;
    ApplySunFromArcAngle();
}

void RenderingSystem::InvalidateTaaHistory()
{
    mTaaHistoryValid = false;
    mTaaResolved = false;
}

void RenderingSystem::ApplyCameraJitter(Camera& camera)
{
    if (!mTaaEnabled || mSceneWidth == 0 || mSceneHeight == 0)
    {
        camera.SetProjectionJitter(0.0f, 0.0f);
        return;
    }

    const int sample = (int)(mHaltonIndex % 16u) + 1;
    ++mHaltonIndex;
    const float jx = (Halton(sample, 2) - 0.5f) * 2.0f / (float)mSceneWidth;
    const float jy = (Halton(sample, 3) - 0.5f) * 2.0f / (float)mSceneHeight;
    camera.SetProjectionJitter(jx, jy);
}

void RenderingSystem::FillTaaConstants(const Camera& camera)
{
    const XMMATRIX view = camera.GetView();
    const XMMATRIX jittered = view * camera.GetProj();
    const XMMATRIX unjittered = view * camera.GetUnjitteredProj();
    const XMMATRIX prev = mPrevCameraValid ? XMLoadFloat4x4(&mPrevUnjitteredViewProj) : unjittered;

    TaaConstants tc{};
    XMStoreFloat4x4(&tc.InvJitteredViewProj, XMMatrixTranspose(XMMatrixInverse(nullptr, jittered)));
    XMStoreFloat4x4(&tc.UnjitteredViewProj, XMMatrixTranspose(unjittered));
    XMStoreFloat4x4(&tc.PrevUnjitteredViewProj, XMMatrixTranspose(prev));
    XMStoreFloat4x4(&tc.JitteredViewProj, XMMatrixTranspose(jittered));
    tc.InvScreen = XMFLOAT2(
        mSceneWidth > 0 ? 1.0f / (float)mSceneWidth : 0.0f,
        mSceneHeight > 0 ? 1.0f / (float)mSceneHeight : 0.0f);
    tc.HasHistory = mTaaHistoryValid ? 1.0f : 0.0f;
    tc.ClampHistory = mTaaClamp ? 1.0f : 0.0f;
    tc.BlendCurrent = 0.1f;
    mTaaCpu = tc;
    if (mTaaCB)
        mTaaCB->CopyData(0, tc);
}

void RenderingSystem::RememberCamera(const Camera& camera)
{
    XMStoreFloat4x4(&mPrevUnjitteredViewProj, camera.GetView() * camera.GetUnjitteredProj());
    mPrevCameraValid = true;
}

void RenderingSystem::CreateTaaTargets(ID3D12Device* device, UINT width, UINT height)
{
    mHistory[0].Reset();
    mHistory[1].Reset();
    mVelocity.Reset();
    mTaaRtvHeap.Reset();
    mTaaHistoryValid = false;
    mTaaResolved = false;
    mTaaRead = 0;
    if (!device || width == 0 || height == 0)
        return;

    D3D12_RESOURCE_DESC desc = {};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width = width;
    desc.Height = height;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.Format = SceneFormat;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;

    D3D12_CLEAR_VALUE clear = {};
    clear.Format = SceneFormat;
    clear.Color[3] = 1.0f;

    for (int i = 0; i < 2; ++i)
    {
        ThrowIfFailed(device->CreateCommittedResource(
            &CD3DX12_HEAP_PROPERTIES(D3D12_HEAP_TYPE_DEFAULT),
            D3D12_HEAP_FLAG_NONE,
            &desc,
            D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
            &clear,
            IID_PPV_ARGS(&mHistory[i])));
        mHistoryState[i] = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    }

    desc.Format = DXGI_FORMAT_R16G16_FLOAT;
    clear.Format = DXGI_FORMAT_R16G16_FLOAT;
    ThrowIfFailed(device->CreateCommittedResource(
        &CD3DX12_HEAP_PROPERTIES(D3D12_HEAP_TYPE_DEFAULT),
        D3D12_HEAP_FLAG_NONE,
        &desc,
        D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
        &clear,
        IID_PPV_ARGS(&mVelocity)));
    mVelocityState = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;

    D3D12_DESCRIPTOR_HEAP_DESC heapDesc = {};
    heapDesc.NumDescriptors = 3;
    heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    ThrowIfFailed(device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&mTaaRtvHeap)));

    UINT inc = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    CD3DX12_CPU_DESCRIPTOR_HANDLE cpu(mTaaRtvHeap->GetCPUDescriptorHandleForHeapStart());
    mHistoryRtv[0] = cpu;
    device->CreateRenderTargetView(mHistory[0].Get(), nullptr, cpu);
    cpu.Offset(1, inc);
    mHistoryRtv[1] = cpu;
    device->CreateRenderTargetView(mHistory[1].Get(), nullptr, cpu);
    cpu.Offset(1, inc);
    mVelocityRtv = cpu;
    D3D12_RENDER_TARGET_VIEW_DESC rtv = {};
    rtv.Format = DXGI_FORMAT_R16G16_FLOAT;
    rtv.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
    device->CreateRenderTargetView(mVelocity.Get(), &rtv, cpu);
}

void RenderingSystem::UpdateTaaSrvs(ID3D12Device* device)
{
    if (!device || !mTaaSrvHeap || !mSceneColor || !mHistory[mTaaRead] || !mVelocity || !mGBuffer.DepthResource())
        return;

    UINT inc = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    CD3DX12_CPU_DESCRIPTOR_HANDLE cpu(mTaaSrvHeap->GetCPUDescriptorHandleForHeapStart());
    D3D12_SHADER_RESOURCE_VIEW_DESC srv = {};
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srv.Texture2D.MipLevels = 1;

    srv.Format = SceneFormat;
    device->CreateShaderResourceView(mSceneColor.Get(), &srv, cpu);
    cpu.Offset(1, inc);
    device->CreateShaderResourceView(mHistory[mTaaRead].Get(), &srv, cpu);
    cpu.Offset(1, inc);
    srv.Format = DXGI_FORMAT_R16G16_FLOAT;
    device->CreateShaderResourceView(mVelocity.Get(), &srv, cpu);
    cpu.Offset(1, inc);

    D3D12_SHADER_RESOURCE_VIEW_DESC depthSrv = {};
    depthSrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    depthSrv.Format = GBuffer::DepthSrvFormat;
    depthSrv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    depthSrv.Texture2D.MipLevels = 1;
    device->CreateShaderResourceView(mGBuffer.DepthResource(), &depthSrv, cpu);

    if (mTaaDepthHeap)
        device->CreateShaderResourceView(mGBuffer.DepthResource(), &depthSrv, mTaaDepthHeap->GetCPUDescriptorHandleForHeapStart());
}

void RenderingSystem::BuildTaaPass(ID3D12Device* device)
{
    mTaaCB = std::make_unique<UploadBuffer<TaaConstants>>(device, 1, true);

    auto vsFull = CompileShaderFile(L"taa_velocity.hlsl", "VSFullscreen", "vs_5_0");
    auto psVel = CompileShaderFile(L"taa_velocity.hlsl", "PSCameraVelocity", "ps_5_0");
    auto vsObj = CompileShaderFile(L"taa.hlsl", "VSObjectVelocity", "vs_5_0");
    auto psObj = CompileShaderFile(L"taa.hlsl", "PSObjectVelocity", "ps_5_0");
    auto vsRes = CompileShaderFile(L"taa.hlsl", "VSFullscreen", "vs_5_0");
    auto psRes = CompileShaderFile(L"taa.hlsl", "PSResolve", "ps_5_0");

    CD3DX12_DESCRIPTOR_RANGE depthRange(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0);
    CD3DX12_ROOT_PARAMETER velSlot[2];
    velSlot[0].InitAsConstantBufferView(0);
    velSlot[1].InitAsDescriptorTable(1, &depthRange);
    CD3DX12_STATIC_SAMPLER_DESC pointClamp(
        0, D3D12_FILTER_MIN_MAG_MIP_POINT,
        D3D12_TEXTURE_ADDRESS_MODE_CLAMP, D3D12_TEXTURE_ADDRESS_MODE_CLAMP, D3D12_TEXTURE_ADDRESS_MODE_CLAMP);
    CD3DX12_ROOT_SIGNATURE_DESC velDesc(2, velSlot, 1, &pointClamp, D3D12_ROOT_SIGNATURE_FLAG_NONE);
    ComPtr<ID3DBlob> serialized, error;
    ThrowIfFailed(D3D12SerializeRootSignature(&velDesc, D3D_ROOT_SIGNATURE_VERSION_1, serialized.GetAddressOf(), error.GetAddressOf()));
    ThrowIfFailed(device->CreateRootSignature(0, serialized->GetBufferPointer(), serialized->GetBufferSize(), IID_PPV_ARGS(&mVelocityRootSignature)));

    CD3DX12_ROOT_PARAMETER objSlot[2];
    objSlot[0].InitAsConstantBufferView(0);
    objSlot[1].InitAsConstantBufferView(1);
    CD3DX12_ROOT_SIGNATURE_DESC objDesc(2, objSlot, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT);
    serialized.Reset();
    error.Reset();
    ThrowIfFailed(D3D12SerializeRootSignature(&objDesc, D3D_ROOT_SIGNATURE_VERSION_1, serialized.GetAddressOf(), error.GetAddressOf()));
    ThrowIfFailed(device->CreateRootSignature(0, serialized->GetBufferPointer(), serialized->GetBufferSize(), IID_PPV_ARGS(&mVelocityObjectRootSignature)));

    CD3DX12_DESCRIPTOR_RANGE taaRange(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 4, 0);
    CD3DX12_ROOT_PARAMETER taaSlot[2];
    taaSlot[0].InitAsConstantBufferView(0);
    taaSlot[1].InitAsDescriptorTable(1, &taaRange);
    CD3DX12_STATIC_SAMPLER_DESC linearClamp(
        0, D3D12_FILTER_MIN_MAG_MIP_LINEAR,
        D3D12_TEXTURE_ADDRESS_MODE_CLAMP, D3D12_TEXTURE_ADDRESS_MODE_CLAMP, D3D12_TEXTURE_ADDRESS_MODE_CLAMP);
    CD3DX12_STATIC_SAMPLER_DESC pointClamp1(
        1, D3D12_FILTER_MIN_MAG_MIP_POINT,
        D3D12_TEXTURE_ADDRESS_MODE_CLAMP, D3D12_TEXTURE_ADDRESS_MODE_CLAMP, D3D12_TEXTURE_ADDRESS_MODE_CLAMP);
    CD3DX12_STATIC_SAMPLER_DESC taaSamplers[2] = { linearClamp, pointClamp1 };
    CD3DX12_ROOT_SIGNATURE_DESC taaDesc(2, taaSlot, 2, taaSamplers, D3D12_ROOT_SIGNATURE_FLAG_NONE);
    serialized.Reset();
    error.Reset();
    ThrowIfFailed(D3D12SerializeRootSignature(&taaDesc, D3D_ROOT_SIGNATURE_VERSION_1, serialized.GetAddressOf(), error.GetAddressOf()));
    ThrowIfFailed(device->CreateRootSignature(0, serialized->GetBufferPointer(), serialized->GetBufferSize(), IID_PPV_ARGS(&mTaaRootSignature)));

    D3D12_GRAPHICS_PIPELINE_STATE_DESC pso = {};
    pso.pRootSignature = mVelocityRootSignature.Get();
    pso.VS = { reinterpret_cast<BYTE*>(vsFull->GetBufferPointer()), vsFull->GetBufferSize() };
    pso.PS = { reinterpret_cast<BYTE*>(psVel->GetBufferPointer()), psVel->GetBufferSize() };
    pso.RasterizerState = CD3DX12_RASTERIZER_DESC(D3D12_DEFAULT);
    pso.BlendState = CD3DX12_BLEND_DESC(D3D12_DEFAULT);
    pso.DepthStencilState.DepthEnable = false;
    pso.DepthStencilState.StencilEnable = false;
    pso.SampleMask = UINT_MAX;
    pso.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pso.NumRenderTargets = 1;
    pso.RTVFormats[0] = DXGI_FORMAT_R16G16_FLOAT;
    pso.SampleDesc.Count = 1;
    ThrowIfFailed(device->CreateGraphicsPipelineState(&pso, IID_PPV_ARGS(&mVelocityPSO)));

    D3D12_INPUT_ELEMENT_DESC layout[] =
    {
        { "POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
        { "NORMAL", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 12, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
        { "TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 24, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
    };
    D3D12_GRAPHICS_PIPELINE_STATE_DESC obj = {};
    obj.InputLayout = { layout, 3 };
    obj.pRootSignature = mVelocityObjectRootSignature.Get();
    obj.VS = { reinterpret_cast<BYTE*>(vsObj->GetBufferPointer()), vsObj->GetBufferSize() };
    obj.PS = { reinterpret_cast<BYTE*>(psObj->GetBufferPointer()), psObj->GetBufferSize() };
    obj.RasterizerState = CD3DX12_RASTERIZER_DESC(D3D12_DEFAULT);
    obj.BlendState = CD3DX12_BLEND_DESC(D3D12_DEFAULT);
    obj.DepthStencilState = CD3DX12_DEPTH_STENCIL_DESC(D3D12_DEFAULT);
    obj.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
    obj.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_LESS_EQUAL;
    obj.SampleMask = UINT_MAX;
    obj.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    obj.NumRenderTargets = 1;
    obj.RTVFormats[0] = DXGI_FORMAT_R16G16_FLOAT;
    obj.DSVFormat = GBuffer::DepthFormat;
    obj.SampleDesc.Count = 1;
    ThrowIfFailed(device->CreateGraphicsPipelineState(&obj, IID_PPV_ARGS(&mVelocityObjectPSO)));

    D3D12_GRAPHICS_PIPELINE_STATE_DESC res = pso;
    res.pRootSignature = mTaaRootSignature.Get();
    res.VS = { reinterpret_cast<BYTE*>(vsRes->GetBufferPointer()), vsRes->GetBufferSize() };
    res.PS = { reinterpret_cast<BYTE*>(psRes->GetBufferPointer()), psRes->GetBufferSize() };
    res.RTVFormats[0] = SceneFormat;
    ThrowIfFailed(device->CreateGraphicsPipelineState(&res, IID_PPV_ARGS(&mTaaPSO)));

    D3D12_DESCRIPTOR_HEAP_DESC heapDesc = {};
    heapDesc.NumDescriptors = 4;
    heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    heapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    ThrowIfFailed(device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&mTaaSrvHeap)));
    heapDesc.NumDescriptors = 1;
    ThrowIfFailed(device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&mTaaDepthHeap)));
}

void RenderingSystem::BeginCameraVelocity(
    ID3D12GraphicsCommandList* cmdList,
    const Camera& camera,
    const D3D12_VIEWPORT& viewport,
    const D3D12_RECT& scissor)
{
    if (!mVelocity || !mVelocityPSO || !mDevice)
        return;

    FillTaaConstants(camera);
    UpdateTaaSrvs(mDevice);

    if (mVelocityState != D3D12_RESOURCE_STATE_RENDER_TARGET)
    {
        auto barrier = CD3DX12_RESOURCE_BARRIER::Transition(mVelocity.Get(), mVelocityState, D3D12_RESOURCE_STATE_RENDER_TARGET);
        cmdList->ResourceBarrier(1, &barrier);
        mVelocityState = D3D12_RESOURCE_STATE_RENDER_TARGET;
    }

    float zero[4] = {};
    cmdList->OMSetRenderTargets(1, &mVelocityRtv, FALSE, nullptr);
    cmdList->ClearRenderTargetView(mVelocityRtv, zero, 0, nullptr);
    cmdList->RSSetViewports(1, &viewport);
    cmdList->RSSetScissorRects(1, &scissor);
    cmdList->SetGraphicsRootSignature(mVelocityRootSignature.Get());
    cmdList->SetPipelineState(mVelocityPSO.Get());
    cmdList->SetGraphicsRootConstantBufferView(0, mTaaCB->Resource()->GetGPUVirtualAddress());
    ID3D12DescriptorHeap* heap = mTaaDepthHeap.Get();
    cmdList->SetDescriptorHeaps(1, &heap);
    cmdList->SetGraphicsRootDescriptorTable(1, mTaaDepthHeap->GetGPUDescriptorHandleForHeapStart());
    DrawFullscreenTriangle(cmdList);
}

void RenderingSystem::BeginObjectVelocity(ID3D12GraphicsCommandList* cmdList)
{
    if (!mVelocityObjectPSO || !mGBuffer.DepthResource())
        return;

    auto barrier = CD3DX12_RESOURCE_BARRIER::Transition(
        mGBuffer.DepthResource(),
        D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
        D3D12_RESOURCE_STATE_DEPTH_READ);
    cmdList->ResourceBarrier(1, &barrier);

    D3D12_CPU_DESCRIPTOR_HANDLE dsv = mGBuffer.DepthDSV();
    cmdList->OMSetRenderTargets(1, &mVelocityRtv, FALSE, &dsv);
    cmdList->SetGraphicsRootSignature(mVelocityObjectRootSignature.Get());
    cmdList->SetPipelineState(mVelocityObjectPSO.Get());
    cmdList->SetGraphicsRootConstantBufferView(0, mTaaCB->Resource()->GetGPUVirtualAddress());
}

void RenderingSystem::EndVelocityPass(ID3D12GraphicsCommandList* cmdList)
{
    D3D12_RESOURCE_BARRIER barriers[2];
    barriers[0] = CD3DX12_RESOURCE_BARRIER::Transition(
        mGBuffer.DepthResource(),
        D3D12_RESOURCE_STATE_DEPTH_READ,
        D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    barriers[1] = CD3DX12_RESOURCE_BARRIER::Transition(
        mVelocity.Get(),
        D3D12_RESOURCE_STATE_RENDER_TARGET,
        D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    cmdList->ResourceBarrier(2, barriers);
    mVelocityState = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
}

void RenderingSystem::ResolveTaa(
    ID3D12GraphicsCommandList* cmdList,
    const D3D12_VIEWPORT& viewport,
    const D3D12_RECT& scissor)
{
    mTaaResolved = false;
    if (!mTaaEnabled || !mHistory[0] || !mTaaPSO || !mDevice)
        return;

    const UINT write = 1u - mTaaRead;
    UpdateTaaSrvs(mDevice);

    if (mHistoryState[write] != D3D12_RESOURCE_STATE_RENDER_TARGET)
    {
        auto toRt = CD3DX12_RESOURCE_BARRIER::Transition(
            mHistory[write].Get(), mHistoryState[write], D3D12_RESOURCE_STATE_RENDER_TARGET);
        cmdList->ResourceBarrier(1, &toRt);
        mHistoryState[write] = D3D12_RESOURCE_STATE_RENDER_TARGET;
    }

    cmdList->OMSetRenderTargets(1, &mHistoryRtv[write], FALSE, nullptr);
    cmdList->RSSetViewports(1, &viewport);
    cmdList->RSSetScissorRects(1, &scissor);
    cmdList->SetGraphicsRootSignature(mTaaRootSignature.Get());
    cmdList->SetPipelineState(mTaaPSO.Get());
    cmdList->SetGraphicsRootConstantBufferView(0, mTaaCB->Resource()->GetGPUVirtualAddress());
    ID3D12DescriptorHeap* heap = mTaaSrvHeap.Get();
    cmdList->SetDescriptorHeaps(1, &heap);
    cmdList->SetGraphicsRootDescriptorTable(1, mTaaSrvHeap->GetGPUDescriptorHandleForHeapStart());
    DrawFullscreenTriangle(cmdList);

    auto toSrv = CD3DX12_RESOURCE_BARRIER::Transition(
        mHistory[write].Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    cmdList->ResourceBarrier(1, &toSrv);
    mHistoryState[write] = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    mTaaRead = write;
    mTaaHistoryValid = true;
    mTaaResolved = true;
}

Microsoft::WRL::ComPtr<ID3DBlob> RenderingSystem::LoadShaderBinary(const wchar_t* fileName) const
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
    ThrowIfFailed(E_FAIL);
    return nullptr;
}

void RenderingSystem::BuildRtPass(ID3D12Device* device)
{
    ComPtr<ID3DBlob> vs = LoadShaderBinary(L"rt_visibility.vs.cso");
    ComPtr<ID3DBlob> ps = LoadShaderBinary(L"rt_visibility.ps.cso");

    CD3DX12_DESCRIPTOR_RANGE srvRange(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 4, 0);
    CD3DX12_ROOT_PARAMETER root[2];
    root[0].InitAsConstantBufferView(0);
    root[1].InitAsDescriptorTable(1, &srvRange);
    CD3DX12_STATIC_SAMPLER_DESC samp(
        0,
        D3D12_FILTER_MIN_MAG_MIP_POINT,
        D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
        D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
        D3D12_TEXTURE_ADDRESS_MODE_CLAMP);
    CD3DX12_ROOT_SIGNATURE_DESC rsDesc(2, root, 1, &samp, D3D12_ROOT_SIGNATURE_FLAG_NONE);
    ComPtr<ID3DBlob> sig;
    ComPtr<ID3DBlob> err;
    ThrowIfFailed(D3D12SerializeRootSignature(&rsDesc, D3D_ROOT_SIGNATURE_VERSION_1, sig.GetAddressOf(), err.GetAddressOf()));
    ThrowIfFailed(device->CreateRootSignature(0, sig->GetBufferPointer(), sig->GetBufferSize(), IID_PPV_ARGS(&mRtRootSignature)));

    D3D12_GRAPHICS_PIPELINE_STATE_DESC pso = {};
    pso.pRootSignature = mRtRootSignature.Get();
    pso.VS = { (BYTE*)vs->GetBufferPointer(), vs->GetBufferSize() };
    pso.PS = { (BYTE*)ps->GetBufferPointer(), ps->GetBufferSize() };
    pso.RasterizerState = CD3DX12_RASTERIZER_DESC(D3D12_DEFAULT);
    pso.BlendState = CD3DX12_BLEND_DESC(D3D12_DEFAULT);
    pso.DepthStencilState.DepthEnable = FALSE;
    pso.SampleMask = UINT_MAX;
    pso.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pso.NumRenderTargets = 1;
    pso.RTVFormats[0] = DXGI_FORMAT_R16G16B16A16_FLOAT;
    pso.SampleDesc.Count = 1;
    ThrowIfFailed(device->CreateGraphicsPipelineState(&pso, IID_PPV_ARGS(&mRtPSO)));

    ComPtr<ID3DBlob> denoiseVs = CompileShaderFile(L"fullscreen.hlsli", "VSFullscreen", "vs_5_0");
    ComPtr<ID3DBlob> denoisePs = CompileShaderFile(L"rt_denoise.hlsl", "PS", "ps_5_0");
    CD3DX12_DESCRIPTOR_RANGE denoiseRange(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 3, 0);
    CD3DX12_ROOT_PARAMETER denoiseRoot[2];
    denoiseRoot[0].InitAsConstantBufferView(0);
    denoiseRoot[1].InitAsDescriptorTable(1, &denoiseRange);
    CD3DX12_ROOT_SIGNATURE_DESC denoiseRs(2, denoiseRoot, 1, &samp, D3D12_ROOT_SIGNATURE_FLAG_NONE);
    sig.Reset();
    err.Reset();
    ThrowIfFailed(D3D12SerializeRootSignature(&denoiseRs, D3D_ROOT_SIGNATURE_VERSION_1, sig.GetAddressOf(), err.GetAddressOf()));
    ThrowIfFailed(device->CreateRootSignature(0, sig->GetBufferPointer(), sig->GetBufferSize(), IID_PPV_ARGS(&mRtDenoiseRootSignature)));

    pso.pRootSignature = mRtDenoiseRootSignature.Get();
    pso.VS = { (BYTE*)denoiseVs->GetBufferPointer(), denoiseVs->GetBufferSize() };
    pso.PS = { (BYTE*)denoisePs->GetBufferPointer(), denoisePs->GetBufferSize() };
    ThrowIfFailed(device->CreateGraphicsPipelineState(&pso, IID_PPV_ARGS(&mRtDenoisePSO)));
}

void RenderingSystem::CreateRtTargets(ID3D12Device* device, UINT width, UINT height)
{
    if (width == 0 || height == 0)
        return;

    mRtRaw.Reset();
    mRtFiltered.Reset();
    mRtRawRtvHeap.Reset();
    mRtFilteredRtvHeap.Reset();

    D3D12_RESOURCE_DESC desc = {};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width = width;
    desc.Height = height;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    desc.SampleDesc.Count = 1;
    desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;

    D3D12_CLEAR_VALUE clear = {};
    clear.Format = desc.Format;
    clear.Color[0] = 1.0f;
    clear.Color[1] = 0.0f;
    clear.Color[2] = 1.0f;
    clear.Color[3] = 1.0f;

    ThrowIfFailed(device->CreateCommittedResource(
        &CD3DX12_HEAP_PROPERTIES(D3D12_HEAP_TYPE_DEFAULT),
        D3D12_HEAP_FLAG_NONE,
        &desc,
        D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
        &clear,
        IID_PPV_ARGS(&mRtRaw)));
    ThrowIfFailed(device->CreateCommittedResource(
        &CD3DX12_HEAP_PROPERTIES(D3D12_HEAP_TYPE_DEFAULT),
        D3D12_HEAP_FLAG_NONE,
        &desc,
        D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
        &clear,
        IID_PPV_ARGS(&mRtFiltered)));
    mRtRawState = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    mRtFilteredState = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;

    D3D12_DESCRIPTOR_HEAP_DESC rtvHeap = {};
    rtvHeap.NumDescriptors = 1;
    rtvHeap.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    ThrowIfFailed(device->CreateDescriptorHeap(&rtvHeap, IID_PPV_ARGS(&mRtRawRtvHeap)));
    ThrowIfFailed(device->CreateDescriptorHeap(&rtvHeap, IID_PPV_ARGS(&mRtFilteredRtvHeap)));
    mRtRawRtv = mRtRawRtvHeap->GetCPUDescriptorHandleForHeapStart();
    mRtFilteredRtv = mRtFilteredRtvHeap->GetCPUDescriptorHandleForHeapStart();
    device->CreateRenderTargetView(mRtRaw.Get(), nullptr, mRtRawRtv);
    device->CreateRenderTargetView(mRtFiltered.Get(), nullptr, mRtFilteredRtv);
    UpdateRtSrvs(device);
    UpdateRtDenoiseSrvs(device);
}

void RenderingSystem::UpdateRtSrvs(ID3D12Device* device)
{
    if (!mGBuffer.DepthResource())
        return;

    if (!mRtSrvHeap)
    {
        D3D12_DESCRIPTOR_HEAP_DESC heap = {};
        heap.NumDescriptors = 4;
        heap.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        heap.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        ThrowIfFailed(device->CreateDescriptorHeap(&heap, IID_PPV_ARGS(&mRtSrvHeap)));
    }

    const UINT inc = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    CD3DX12_CPU_DESCRIPTOR_HANDLE cpu(mRtSrvHeap->GetCPUDescriptorHandleForHeapStart());

    D3D12_SHADER_RESOURCE_VIEW_DESC srv = {};
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srv.Texture2D.MipLevels = 1;
    srv.Format = GBuffer::DepthSrvFormat;
    device->CreateShaderResourceView(mGBuffer.DepthResource(), &srv, cpu);
    cpu.Offset(1, inc);
    srv.Format = GBuffer::NormalFormat;
    device->CreateShaderResourceView(mGBuffer.NormalResource(), &srv, cpu);
    cpu.Offset(1, inc);
    srv.Format = GBuffer::DepthSrvFormat;
    device->CreateShaderResourceView(mGBuffer.DepthResource(), &srv, cpu);
    cpu.Offset(1, inc);

    const D3D12_GPU_VIRTUAL_ADDRESS tlas = mRaytracing.GetTlasAddress();
    if (tlas == 0)
        return;

    D3D12_SHADER_RESOURCE_VIEW_DESC asSrv = {};
    asSrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    asSrv.ViewDimension = D3D12_SRV_DIMENSION_RAYTRACING_ACCELERATION_STRUCTURE;
    asSrv.RaytracingAccelerationStructure.Location = tlas;
    device->CreateShaderResourceView(nullptr, &asSrv, cpu);
}

void RenderingSystem::UpdateRtDenoiseSrvs(ID3D12Device* device)
{
    if (!mRtRaw || !mGBuffer.DepthResource())
        return;

    if (!mRtDenoiseSrvHeap)
    {
        D3D12_DESCRIPTOR_HEAP_DESC heap = {};
        heap.NumDescriptors = 3;
        heap.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        heap.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        ThrowIfFailed(device->CreateDescriptorHeap(&heap, IID_PPV_ARGS(&mRtDenoiseSrvHeap)));
    }

    const UINT inc = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    CD3DX12_CPU_DESCRIPTOR_HANDLE cpu(mRtDenoiseSrvHeap->GetCPUDescriptorHandleForHeapStart());
    D3D12_SHADER_RESOURCE_VIEW_DESC srv = {};
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srv.Texture2D.MipLevels = 1;
    srv.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    device->CreateShaderResourceView(mRtRaw.Get(), &srv, cpu);
    cpu.Offset(1, inc);
    srv.Format = GBuffer::DepthSrvFormat;
    device->CreateShaderResourceView(mGBuffer.DepthResource(), &srv, cpu);
    cpu.Offset(1, inc);
    srv.Format = GBuffer::NormalFormat;
    device->CreateShaderResourceView(mGBuffer.NormalResource(), &srv, cpu);
}

void RenderingSystem::DrawRtVisibility(
    ID3D12GraphicsCommandList* cmdList,
    const D3D12_VIEWPORT& viewport,
    const D3D12_RECT& scissor)
{
    if (!mRtPSO || !mRtDenoisePSO || !mRtSrvHeap || !mRtRaw || !mRtFiltered || mRaytracing.GetTlasAddress() == 0)
        return;

    RtShadowConstants cb{};
    cb.LightDir = mLightingCpu.DirectionalDir;
    cb.RtParams = XMFLOAT4(mSunAngularRadius, Config::RtMaxTraceDistance, Config::RtSelfBias, 0.0f);
    cb.InvViewProj = mLightingCpu.InvViewProj;
    mRtShadowCB->CopyData(0, cb);

    if (mRtRawState != D3D12_RESOURCE_STATE_RENDER_TARGET)
    {
        cmdList->ResourceBarrier(1, &CD3DX12_RESOURCE_BARRIER::Transition(
            mRtRaw.Get(), mRtRawState, D3D12_RESOURCE_STATE_RENDER_TARGET));
        mRtRawState = D3D12_RESOURCE_STATE_RENDER_TARGET;
    }

    cmdList->SetGraphicsRootSignature(mRtRootSignature.Get());
    cmdList->SetPipelineState(mRtPSO.Get());
    ID3D12DescriptorHeap* traceHeaps[] = { mRtSrvHeap.Get() };
    cmdList->SetDescriptorHeaps(1, traceHeaps);
    cmdList->SetGraphicsRootConstantBufferView(0, mRtShadowCB->Resource()->GetGPUVirtualAddress());
    cmdList->SetGraphicsRootDescriptorTable(1, mRtSrvHeap->GetGPUDescriptorHandleForHeapStart());
    cmdList->RSSetViewports(1, &viewport);
    cmdList->RSSetScissorRects(1, &scissor);
    cmdList->OMSetRenderTargets(1, &mRtRawRtv, FALSE, nullptr);
    const float one[4] = { 1.0f, 0.0f, 1.0f, 1.0f };
    cmdList->ClearRenderTargetView(mRtRawRtv, one, 0, nullptr);
    DrawFullscreenTriangle(cmdList);

    cmdList->ResourceBarrier(1, &CD3DX12_RESOURCE_BARRIER::Transition(
        mRtRaw.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE));
    mRtRawState = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;

    if (mRtFilteredState != D3D12_RESOURCE_STATE_RENDER_TARGET)
    {
        cmdList->ResourceBarrier(1, &CD3DX12_RESOURCE_BARRIER::Transition(
            mRtFiltered.Get(), mRtFilteredState, D3D12_RESOURCE_STATE_RENDER_TARGET));
        mRtFilteredState = D3D12_RESOURCE_STATE_RENDER_TARGET;
    }

    RtDenoiseConstants denoise{};
    denoise.InvViewProj = mLightingCpu.InvViewProj;
    denoise.Camera = XMFLOAT4(
        mLightingCpu.CameraWorld.x,
        mLightingCpu.CameraWorld.y,
        mLightingCpu.CameraWorld.z,
        mLightingCpu.CameraLook.w);
    denoise.Params = XMFLOAT4(
        mSunAngularRadius,
        mRtFilter ? 1.0f : 0.0f,
        mSceneWidth > 0 ? 1.0f / (float)mSceneWidth : 0.0f,
        mSceneHeight > 0 ? 1.0f / (float)mSceneHeight : 0.0f);
    mRtDenoiseCB->CopyData(0, denoise);

    cmdList->SetGraphicsRootSignature(mRtDenoiseRootSignature.Get());
    cmdList->SetPipelineState(mRtDenoisePSO.Get());
    ID3D12DescriptorHeap* denoiseHeaps[] = { mRtDenoiseSrvHeap.Get() };
    cmdList->SetDescriptorHeaps(1, denoiseHeaps);
    cmdList->SetGraphicsRootConstantBufferView(0, mRtDenoiseCB->Resource()->GetGPUVirtualAddress());
    cmdList->SetGraphicsRootDescriptorTable(1, mRtDenoiseSrvHeap->GetGPUDescriptorHandleForHeapStart());
    cmdList->OMSetRenderTargets(1, &mRtFilteredRtv, FALSE, nullptr);
    cmdList->ClearRenderTargetView(mRtFilteredRtv, one, 0, nullptr);
    DrawFullscreenTriangle(cmdList);

    cmdList->ResourceBarrier(1, &CD3DX12_RESOURCE_BARRIER::Transition(
        mRtFiltered.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE));
    mRtFilteredState = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
}

bool RenderingSystem::InitRaytracing(Scene& scene, ID3D12GraphicsCommandList* cmdList)
{
    if (!mRaytracing.IsSupported())
        return false;
    mRtReady = mRaytracing.BuildFromScene(scene, cmdList);
    if (mRtReady && mDevice)
        UpdateRtSrvs(mDevice);
    return mRtReady;
}

void RenderingSystem::UpdateRaytracing(Scene& scene, ID3D12GraphicsCommandList* cmdList)
{
    if (!mRtReady)
        return;
    mRaytracing.UpdateFromScene(scene, cmdList);
}

void RenderingSystem::CycleShadowMode()
{
    if (!mRaytracing.IsSupported() || !mRtReady)
    {
        mShadowMode = (mShadowMode == ShadowRenderMode::Off) ? ShadowRenderMode::HardCsm : ShadowRenderMode::Off;
        return;
    }
    const UINT next = ((UINT)mShadowMode + 1u) % 3u;
    mShadowMode = (ShadowRenderMode)next;
}

void RenderingSystem::SetShadowMode(ShadowRenderMode mode)
{
    if (mode == ShadowRenderMode::SoftRt && (!mRaytracing.IsSupported() || !mRtReady))
        mode = ShadowRenderMode::HardCsm;
    mShadowMode = mode;
}

void RenderingSystem::AdjustSunAngularRadius(float delta)
{
    mSunAngularRadius = (std::max)(0.001f, (std::min)(0.08f, mSunAngularRadius + delta));
}
