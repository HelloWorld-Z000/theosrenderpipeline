#pragma once

#include "AnrCutGuard.h"

#include <d3d12.h>
#include <wrl/client.h>

namespace TheosRenderPipeline::ANR
{
    // GPU compute pass that computes the 32x18 CutGuard scene signature from the
    // HUD-less texture and copies it into a caller-supplied readback buffer.
    class SceneSignaturePass
    {
    public:
        static constexpr UINT64 kSignatureBytes = sizeof(CutGuard::Signature);

        bool Initialize(ID3D12Device* device);
        void Record(ID3D12GraphicsCommandList* list, ID3D12Resource* hudless,
            DXGI_FORMAT colorFormat, bool hdr10, ID3D12Resource* readback, UINT64 readbackOffset);
        void Reset();

    private:
        Microsoft::WRL::ComPtr<ID3D12Device> device_;
        Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> descriptors_;
        Microsoft::WRL::ComPtr<ID3D12RootSignature> rootSignature_;
        Microsoft::WRL::ComPtr<ID3D12PipelineState> pipeline_;
        Microsoft::WRL::ComPtr<ID3D12Resource> signatureBuffer_;
    };
}
