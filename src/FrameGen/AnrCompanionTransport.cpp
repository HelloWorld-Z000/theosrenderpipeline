#include "AnrCompanionTransport.h"

#include "AnrAsyncStats.h"
#include "D3D12Helpers.h"
#include "../PluginPaths.h"

#include <dxgi1_6.h>

#include <algorithm>

namespace TheosRenderPipeline::ANR
{
    namespace
    {
        using Microsoft::WRL::ComPtr;

        HRESULT CreateSharedFencePair(ID3D12Device* owner, ID3D12Device* other,
            ComPtr<ID3D12Fence>& mine, ComPtr<ID3D12Fence>& theirs)
        {
            constexpr auto flags = D3D12_FENCE_FLAG_SHARED | D3D12_FENCE_FLAG_SHARED_CROSS_ADAPTER;
            auto hr = owner->CreateFence(0, flags, IID_PPV_ARGS(&mine));
            if (FAILED(hr)) { return hr; }
            HANDLE handle{};
            hr = owner->CreateSharedHandle(mine.Get(), nullptr, GENERIC_ALL, nullptr, &handle);
            if (FAILED(hr)) { return hr; }
            hr = other->OpenSharedHandle(handle, IID_PPV_ARGS(&theirs));
            CloseHandle(handle);
            return hr;
        }
    }

    HRESULT CompanionTransport::Open(ID3D12Device* game, const std::wstring& companionName,
        ComPtr<ID3D12Device>& outDevice, std::string& outDescription)
    {
        if (!game) { return E_INVALIDARG; }
        if (_wcsicmp(companionName.c_str(), L"loopback") == 0) {
            outDevice = game;
            outDescription = "loopback transport on the game GPU";
        } else {
            ComPtr<IDXGIFactory1> factory;
            auto hr = CreateDXGIFactory1(IID_PPV_ARGS(&factory));
            if (FAILED(hr)) { return hr; }
            const auto gameLuid = D3D12Helpers::LuidToUInt64(game->GetAdapterLuid());
            ComPtr<IDXGIAdapter1> chosen;
            for (UINT i = 0;; ++i) {
                ComPtr<IDXGIAdapter1> adapter;
                hr = factory->EnumAdapters1(i, &adapter);
                if (hr == DXGI_ERROR_NOT_FOUND) { break; }
                if (FAILED(hr)) { return hr; }
                DXGI_ADAPTER_DESC1 desc{};
                if (FAILED(adapter->GetDesc1(&desc)) || (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) ||
                    D3D12Helpers::LuidToUInt64(desc.AdapterLuid) == gameLuid ||
                    _wcsicmp(desc.Description, companionName.c_str()) != 0) {
                    continue;
                }
                if (chosen) { return HRESULT_FROM_WIN32(ERROR_DUP_NAME); }
                chosen = std::move(adapter);
            }
            if (!chosen) { return DXGI_ERROR_NOT_FOUND; }
            hr = D3D12CreateDevice(chosen.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&outDevice));
            if (FAILED(hr)) { return hr; }
            outDescription = PluginPaths::ToUtf8(companionName);
        }

        D3D12_COMMAND_QUEUE_DESC copyDesc{};
        copyDesc.Type = D3D12_COMMAND_LIST_TYPE_COPY;
        auto hr = game->CreateCommandQueue(&copyDesc, IID_PPV_ARGS(&copyQueue_));
        if (SUCCEEDED(hr)) { hr = copied_.Create(game); }
        if (FAILED(hr)) { return hr; }
        copyLists_.device = game;
        copyLists_.type = D3D12_COMMAND_LIST_TYPE_COPY;
        // ready: game copy queue -> companion. free: companion -> game copy queue.
        hr = CreateSharedFencePair(game, outDevice.Get(), readyLocal_, readyRemote_);
        if (SUCCEEDED(hr)) { hr = CreateSharedFencePair(outDevice.Get(), game, freeRemote_, freeLocal_); }
        if (SUCCEEDED(hr)) { active_ = true; }
        return hr;
    }

    HRESULT CompanionTransport::EnsureSlot(ID3D12Device* game, ID3D12Device* device, CompanionSlotState& slot,
        const std::array<D3D12_RESOURCE_DESC, kAsyncImages>& descs, bool guides)
    {
        std::array<D3D12_PLACED_SUBRESOURCE_FOOTPRINT, kAsyncImages> layout{};
        const unsigned count = guides ? kAsyncImages : 1;
        UINT64 bytes{};
        for (unsigned i = 0; i < count; ++i) {
            bytes = (bytes + D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT - 1) &
                ~UINT64(D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT - 1);
            UINT64 imageBytes{};
            game->GetCopyableFootprints(&descs[i], 0, 1, 0, &layout[i], nullptr, nullptr, &imageBytes);
            if (!imageBytes || imageBytes == UINT64_MAX) { return E_INVALIDARG; }
            layout[i].Offset = bytes;
            bytes += imageBytes;
        }

        D3D12_RESOURCE_DESC buffer{};
        buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        buffer.Width = bytes;
        buffer.Height = 1;
        buffer.DepthOrArraySize = 1;
        buffer.MipLevels = 1;
        buffer.SampleDesc.Count = 1;
        buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        buffer.Flags = D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER;
        const auto local = game->GetResourceAllocationInfo(0, 1, &buffer);
        const auto remote = device->GetResourceAllocationInfo(0, 1, &buffer);
        if (local.SizeInBytes == UINT64_MAX || remote.SizeInBytes == UINT64_MAX) { return E_INVALIDARG; }

        D3D12_HEAP_DESC heap{};
        heap.SizeInBytes = (std::max)(local.SizeInBytes, remote.SizeInBytes);
        heap.Properties.Type = D3D12_HEAP_TYPE_DEFAULT;
        heap.Flags = D3D12_HEAP_FLAG_SHARED | D3D12_HEAP_FLAG_SHARED_CROSS_ADAPTER;
        ComPtr<ID3D12Heap> localHeap, remoteHeap;
        auto hr = game->CreateHeap(&heap, IID_PPV_ARGS(&localHeap));
        if (FAILED(hr)) { return hr; }
        HANDLE handle{};
        hr = game->CreateSharedHandle(localHeap.Get(), nullptr, GENERIC_ALL, nullptr, &handle);
        if (FAILED(hr)) { return hr; }
        hr = device->OpenSharedHandle(handle, IID_PPV_ARGS(&remoteHeap));
        CloseHandle(handle);
        if (FAILED(hr)) { return hr; }

        ComPtr<ID3D12Resource> bufferLocal, bufferRemote;
        hr = game->CreatePlacedResource(localHeap.Get(), 0, &buffer, D3D12_RESOURCE_STATE_COMMON,
            nullptr, IID_PPV_ARGS(&bufferLocal));
        if (SUCCEEDED(hr)) {
            hr = device->CreatePlacedResource(remoteHeap.Get(), 0, &buffer, D3D12_RESOURCE_STATE_COMMON,
                nullptr, IID_PPV_ARGS(&bufferRemote));
        }
        for (unsigned i = 0; SUCCEEDED(hr) && i < count; ++i) {
            if (!slot.remote[i] || !SameTextureDesc(slot.remote[i]->GetDesc(), descs[i])) {
                auto desc = descs[i];
                desc.Flags = D3D12_RESOURCE_FLAG_NONE;
                hr = CreateTexture2D(device, desc, slot.remote[i]);
            }
        }
        if (FAILED(hr)) { return hr; }
        slot.bufferLocal = std::move(bufferLocal);
        slot.bufferRemote = std::move(bufferRemote);
        slot.layout = layout;
        slot.transportGuides = guides;
        AsyncLog("[ANR async] transport buffer {:.1f} MB for {}",
            static_cast<double>(bytes) / (1024.0 * 1024.0),
            guides ? "the real frame and four guides" : "the real frame");
        return S_OK;
    }

    HRESULT CompanionTransport::SubmitFromGame(CompanionSlotState& slot,
        const std::array<ComPtr<ID3D12Resource>, kAsyncImages>& locals,
        bool guides, ID3D12Fence* readyFence, UINT64 readyValue, UINT64 sequence)
    {
        auto hr = copyQueue_->Wait(readyFence, readyValue);
        if (SUCCEEDED(hr) && slot.lastUse) { hr = copyQueue_->Wait(freeLocal_.Get(), slot.lastUse); }
        ID3D12GraphicsCommandList* list{};
        if (SUCCEEDED(hr)) { hr = copyLists_.Begin(copied_, &list); }
        if (FAILED(hr)) { return hr; }
        const unsigned count = guides ? kAsyncImages : 1;
        for (unsigned i = 0; i < count; ++i) {
            CopyThroughBuffer(list, locals[i].Get(), slot.bufferLocal.Get(), slot.layout[i], true);
        }
        hr = copyLists_.Submit(copyQueue_.Get(), copied_);
        if (SUCCEEDED(hr)) { hr = copyQueue_->Signal(readyLocal_.Get(), sequence); }
        return hr;
    }

    HRESULT CompanionTransport::WaitReadyOn(ID3D12CommandQueue* target, UINT64 sequence) const
    {
        return target ? target->Wait(readyRemote_.Get(), sequence) : E_UNEXPECTED;
    }

    void CompanionTransport::RecordReceive(ID3D12GraphicsCommandList* list, CompanionSlotState& slot, bool guides,
        std::array<ID3D12Resource*, kAsyncImages>& outInputs) const
    {
        const unsigned count = guides ? kAsyncImages : 1;
        for (unsigned i = 0; i < count; ++i) {
            CopyThroughBuffer(list, slot.remote[i].Get(), slot.bufferRemote.Get(), slot.layout[i], false);
            outInputs[i] = slot.remote[i].Get();
        }
    }

    HRESULT CompanionTransport::SignalFreeOn(ID3D12CommandQueue* queue, UINT64 sequence) const
    {
        return queue && freeRemote_ ? queue->Signal(freeRemote_.Get(), sequence) : E_UNEXPECTED;
    }

    void CompanionTransport::SignalEmergencyFree() const
    {
        if (freeRemote_) { (void)freeRemote_->Signal(UINT64_MAX - 1); }
    }

    HRESULT CompanionTransport::WaitCopiedAll() const
    {
        return active_ && copied_.fence ? copied_.WaitAll() : S_OK;
    }
}
