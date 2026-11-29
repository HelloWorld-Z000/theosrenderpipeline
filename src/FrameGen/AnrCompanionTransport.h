#pragma once

#include "AnrD3D12Primitives.h"

#include <d3d12.h>
#include <wrl/client.h>

#include <array>
#include <cstdint>
#include <string>

namespace TheosRenderPipeline::ANR
{
    inline constexpr unsigned kAsyncImages = 5; // real, hudless, ui, depth, motion

    struct CompanionSlotState
    {
        std::array<Microsoft::WRL::ComPtr<ID3D12Resource>, kAsyncImages> remote;
        Microsoft::WRL::ComPtr<ID3D12Resource> bufferLocal;
        Microsoft::WRL::ComPtr<ID3D12Resource> bufferRemote;
        std::array<D3D12_PLACED_SUBRESOURCE_FOOTPRINT, kAsyncImages> layout{};
        bool transportGuides{};
        bool stale{};
        UINT64 lastUse{};
    };

    // Optional cross-adapter (or "loopback") transport moving a real frame and
    // its four guides from the game GPU onto a companion GPU via a shared
    // cross-adapter buffer and fences.
    class CompanionTransport
    {
    public:
        HRESULT Open(ID3D12Device* game, const std::wstring& companionName,
            Microsoft::WRL::ComPtr<ID3D12Device>& outDevice, std::string& outDescription);

        bool Active() const { return active_; }
        ID3D12Fence* FreeFenceLocal() const { return freeLocal_.Get(); }

        HRESULT EnsureSlot(ID3D12Device* game, ID3D12Device* device, CompanionSlotState& slot,
            const std::array<D3D12_RESOURCE_DESC, kAsyncImages>& descs, bool guides);
        HRESULT SubmitFromGame(CompanionSlotState& slot,
            const std::array<Microsoft::WRL::ComPtr<ID3D12Resource>, kAsyncImages>& locals,
            bool guides, ID3D12Fence* readyFence, UINT64 readyValue, UINT64 sequence);
        HRESULT WaitReadyOn(ID3D12CommandQueue* target, UINT64 sequence) const;
        void RecordReceive(ID3D12GraphicsCommandList* list, CompanionSlotState& slot, bool guides,
            std::array<ID3D12Resource*, kAsyncImages>& outInputs) const;
        HRESULT SignalFreeOn(ID3D12CommandQueue* queue, UINT64 sequence) const;
        void SignalEmergencyFree() const;
        HRESULT WaitCopiedAll() const;

    private:
        bool active_{};
        Microsoft::WRL::ComPtr<ID3D12CommandQueue> copyQueue_;
        FenceTimeline copied_;
        CommandListPool copyLists_;
        Microsoft::WRL::ComPtr<ID3D12Fence> readyLocal_;
        Microsoft::WRL::ComPtr<ID3D12Fence> readyRemote_;
        Microsoft::WRL::ComPtr<ID3D12Fence> freeLocal_;
        Microsoft::WRL::ComPtr<ID3D12Fence> freeRemote_;
    };
}
