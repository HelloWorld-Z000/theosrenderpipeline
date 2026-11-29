#include "AnrSceneSignature.h"

#include "AnrD3D12Primitives.h"
#include "D3D12Helpers.h"

#include <d3dcompiler.h>

#include <cstring>

namespace TheosRenderPipeline::ANR
{
    namespace
    {
        using Microsoft::WRL::ComPtr;

        static_assert(sizeof(CutGuard::Tile) == 12 && CutGuard::columns == 32 && CutGuard::rows == 18);

        constexpr auto kSignatureShader = R"(
Texture2D<float4> scene : register(t0);
RWByteAddressBuffer output : register(u0);
cbuffer SceneEncoding : register(b0) { uint hdr10; };

float3 SignatureRGB(float3 rgb)
{
    if (!hdr10) return rgb;
    // Restore contrast compressed by PQ before the SDR-calibrated cut test.
    // This affects the signature only. ANR still receives the original PQ.
    float3 p = pow(saturate(rgb), 32.0 / 2523.0);
    float3 relative = pow(max(p - 3424.0 / 4096.0, 0.0) /
        max(2413.0 / 128.0 - (2392.0 / 128.0) * p, 0.0001), 16384.0 / 2610.0);
    return pow(saturate(relative * 20.0), 1.0 / 2.2);
}

[numthreads(8, 6, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    uint width, height;
    scene.GetDimensions(width, height);
    float3 sum = 0;
    for (uint y = 1; y < 8; y += 2)
        for (uint x = 1; x < 8; x += 2)
            sum += SignatureRGB(scene.Load(int3((id.x * 8 + x) * width / 256,
                                               (id.y * 8 + y) * height / 144, 0)).rgb);
    output.Store3((id.y * 32 + id.x) * 12, asuint(sum / 16));
})";

        ID3DBlob* CompiledSignatureShader()
        {
            static ComPtr<ID3DBlob> cached = [] {
                ComPtr<ID3DBlob> shader;
                if (FAILED(D3DCompile(kSignatureShader, std::strlen(kSignatureShader), "ANRSceneSignature",
                        nullptr, nullptr, "main", "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &shader, nullptr))) {
                    return ComPtr<ID3DBlob>{};
                }
                return shader;
            }();
            return cached.Get();
        }
    }

    bool SceneSignaturePass::Initialize(ID3D12Device* device)
    {
        Reset();
        if (!device) { return false; }
        auto* shader = CompiledSignatureShader();
        if (!shader) { return false; }

        D3D12_DESCRIPTOR_HEAP_DESC descriptorDesc{};
        descriptorDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        descriptorDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        descriptorDesc.NumDescriptors = 1;
        if (FAILED(device->CreateDescriptorHeap(&descriptorDesc, IID_PPV_ARGS(&descriptors_)))) {
            Reset();
            return false;
        }

        D3D12_DESCRIPTOR_RANGE range{ D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0 };
        D3D12_ROOT_PARAMETER bindings[3]{};
        bindings[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        bindings[0].DescriptorTable = { 1, &range };
        bindings[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
        bindings[1].Descriptor = { 0, 0 };
        bindings[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        bindings[2].Constants = { 0, 0, 1 };
        D3D12_ROOT_SIGNATURE_DESC rootDesc{ 3, bindings, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE };
        ComPtr<ID3DBlob> rootData;
        if (FAILED(D3D12SerializeRootSignature(&rootDesc, D3D_ROOT_SIGNATURE_VERSION_1, &rootData, nullptr)) ||
            FAILED(device->CreateRootSignature(0, rootData->GetBufferPointer(), rootData->GetBufferSize(),
                IID_PPV_ARGS(&rootSignature_)))) {
            Reset();
            return false;
        }

        D3D12_COMPUTE_PIPELINE_STATE_DESC pipelineDesc{};
        pipelineDesc.pRootSignature = rootSignature_.Get();
        pipelineDesc.CS = { shader->GetBufferPointer(), shader->GetBufferSize() };
        if (FAILED(device->CreateComputePipelineState(&pipelineDesc, IID_PPV_ARGS(&pipeline_))) ||
            FAILED(CreateBuffer(device, kSignatureBytes, D3D12_HEAP_TYPE_DEFAULT,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS, signatureBuffer_, true))) {
            Reset();
            return false;
        }
        device_ = device;
        return true;
    }

    void SceneSignaturePass::Record(ID3D12GraphicsCommandList* list, ID3D12Resource* hudless,
        DXGI_FORMAT colorFormat, bool hdr10, ID3D12Resource* readback, UINT64 readbackOffset)
    {
        D3D12_SHADER_RESOURCE_VIEW_DESC view{};
        view.Format = colorFormat;
        view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        view.Texture2D.MipLevels = 1;
        device_->CreateShaderResourceView(hudless, &view, descriptors_->GetCPUDescriptorHandleForHeapStart());

        D3D12Helpers::Transition(list, hudless, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        ID3D12DescriptorHeap* heaps[]{ descriptors_.Get() };
        list->SetDescriptorHeaps(1, heaps);
        list->SetComputeRootSignature(rootSignature_.Get());
        list->SetPipelineState(pipeline_.Get());
        list->SetComputeRootDescriptorTable(0, descriptors_->GetGPUDescriptorHandleForHeapStart());
        list->SetComputeRootUnorderedAccessView(1, signatureBuffer_->GetGPUVirtualAddress());
        list->SetComputeRoot32BitConstant(2, hdr10 ? 1u : 0u, 0);
        list->Dispatch(4, 3, 1);

        D3D12Helpers::BarrierBatch barriers(list);
        barriers.Add(hudless, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON)
            .Add(signatureBuffer_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE)
            .Flush();
        list->CopyBufferRegion(readback, readbackOffset, signatureBuffer_.Get(), 0, kSignatureBytes);
        D3D12Helpers::Transition(list, signatureBuffer_.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    }

    void SceneSignaturePass::Reset()
    {
        signatureBuffer_.Reset();
        pipeline_.Reset();
        rootSignature_.Reset();
        descriptors_.Reset();
        device_.Reset();
    }
}
