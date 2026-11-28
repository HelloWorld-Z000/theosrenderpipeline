#pragma once

#include "D3D12Helpers.h"

#include <Windows.h>
#include <d3d12.h>
#include <dxgi.h>
#include <wrl/client.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <optional>
#include <thread>
#include <vector>

namespace TheosRenderPipeline::ANR
{
    inline constexpr DWORD kWaitLimitMs = 5000;

    inline bool SameTextureDesc(const D3D12_RESOURCE_DESC& a, const D3D12_RESOURCE_DESC& b)
    {
        return a.Dimension == b.Dimension && a.Width == b.Width && a.Height == b.Height && a.Format == b.Format &&
            a.MipLevels == b.MipLevels && a.DepthOrArraySize == b.DepthOrArraySize &&
            a.SampleDesc.Count == b.SampleDesc.Count;
    }

    inline bool MatchesTexture2D(const D3D12_RESOURCE_DESC& desc, DXGI_FORMAT format, UINT64 width, UINT height)
    {
        return desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && desc.Format == format &&
            desc.Width == width && desc.Height == height && desc.MipLevels == 1 &&
            desc.DepthOrArraySize == 1 && desc.SampleDesc.Count == 1;
    }

    inline HRESULT CreateCommittedResource(ID3D12Device* device, const D3D12_RESOURCE_DESC& desc,
        D3D12_HEAP_TYPE heapType, D3D12_RESOURCE_STATES state, Microsoft::WRL::ComPtr<ID3D12Resource>& out)
    {
        if (!device) { return E_INVALIDARG; }
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = heapType;
        return device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr,
            IID_PPV_ARGS(out.ReleaseAndGetAddressOf()));
    }

    inline HRESULT CreateBuffer(ID3D12Device* device, UINT64 bytes, D3D12_HEAP_TYPE heapType,
        D3D12_RESOURCE_STATES state, Microsoft::WRL::ComPtr<ID3D12Resource>& out, bool uav = false)
    {
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        desc.Width = bytes;
        desc.Height = 1;
        desc.DepthOrArraySize = 1;
        desc.MipLevels = 1;
        desc.SampleDesc.Count = 1;
        desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        desc.Flags = uav ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE;
        return CreateCommittedResource(device, desc, heapType, state, out);
    }

    inline HRESULT CreateTexture2D(ID3D12Device* device, D3D12_RESOURCE_DESC desc,
        Microsoft::WRL::ComPtr<ID3D12Resource>& out,
        D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON)
    {
        if (!device || desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || desc.MipLevels != 1 ||
            desc.DepthOrArraySize != 1 || desc.SampleDesc.Count != 1 || desc.Width > 16384 || desc.Height > 16384) {
            return E_INVALIDARG;
        }
        desc.Alignment = 0;
        desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        return CreateCommittedResource(device, desc, D3D12_HEAP_TYPE_DEFAULT, state, out);
    }

    // Textures enter and leave COMMON, as everywhere else in TRP.
    inline void CopyTexture(ID3D12GraphicsCommandList* list, ID3D12Resource* source, ID3D12Resource* destination)
    {
        D3D12Helpers::BarrierBatch barriers(list);
        barriers.Add(source, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE)
            .Add(destination, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST)
            .Flush();
        list->CopyResource(destination, source);
        barriers.Add(source, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON)
            .Add(destination, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON)
            .Flush();
    }

    // Cross-adapter buffers stay in COMMON; copies promote and decay them.
    inline void CopyThroughBuffer(ID3D12GraphicsCommandList* list, ID3D12Resource* texture, ID3D12Resource* buffer,
        const D3D12_PLACED_SUBRESOURCE_FOOTPRINT& layout, bool toBuffer)
    {
        D3D12_TEXTURE_COPY_LOCATION image{};
        image.pResource = texture;
        image.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        image.SubresourceIndex = 0;
        D3D12_TEXTURE_COPY_LOCATION memory{};
        memory.pResource = buffer;
        memory.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        memory.PlacedFootprint = layout;
        const auto state = toBuffer ? D3D12_RESOURCE_STATE_COPY_SOURCE : D3D12_RESOURCE_STATE_COPY_DEST;
        D3D12Helpers::Transition(list, texture, D3D12_RESOURCE_STATE_COMMON, state);
        list->CopyTextureRegion(toBuffer ? &memory : &image, 0, 0, 0, toBuffer ? &image : &memory, nullptr);
        D3D12Helpers::Transition(list, texture, state, D3D12_RESOURCE_STATE_COMMON);
    }

    // A fence on one device with a bounded CPU wait that treats UINT64_MAX as
    // device removal instead of completion.
    struct FenceTimeline
    {
        Microsoft::WRL::ComPtr<ID3D12Fence> fence;
        HANDLE event{};
        UINT64 value{};

        FenceTimeline() = default;
        FenceTimeline(const FenceTimeline&) = delete;
        FenceTimeline& operator=(const FenceTimeline&) = delete;
        ~FenceTimeline() { Close(); }

        void Close()
        {
            if (event) {
                CloseHandle(event);
                event = nullptr;
            }
            fence.Reset();
            value = 0;
        }

        HRESULT Create(ID3D12Device* device, D3D12_FENCE_FLAGS flags = D3D12_FENCE_FLAG_NONE)
        {
            Close();
            if (!device) { return E_INVALIDARG; }
            event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            if (!event) { return HRESULT_FROM_WIN32(GetLastError()); }
            const auto hr = device->CreateFence(0, flags, IID_PPV_ARGS(&fence));
            if (FAILED(hr)) { Close(); }
            return hr;
        }

        HRESULT Signal(ID3D12CommandQueue* queue)
        {
            if (!queue || !fence) { return E_UNEXPECTED; }
            const UINT64 next = value + 1;
            const auto hr = queue->Signal(fence.Get(), next);
            if (SUCCEEDED(hr)) { value = next; }
            return hr;
        }

        HRESULT Wait(UINT64 target, DWORD timeoutMs = kWaitLimitMs) const
        {
            if (!fence || !event) { return E_UNEXPECTED; }
            const UINT64 completed = fence->GetCompletedValue();
            if (completed == UINT64_MAX) { return DXGI_ERROR_DEVICE_REMOVED; }
            if (completed >= target) { return S_OK; }
            const auto hr = fence->SetEventOnCompletion(target, event);
            if (FAILED(hr)) { return hr; }
            (void)WaitForSingleObject(event, timeoutMs);
            const UINT64 after = fence->GetCompletedValue();
            if (after == UINT64_MAX) { return DXGI_ERROR_DEVICE_REMOVED; }
            return after >= target ? S_OK : DXGI_ERROR_WAIT_TIMEOUT;
        }

        HRESULT WaitAll(DWORD timeoutMs = kWaitLimitMs) const
        {
            return fence ? Wait(value, timeoutMs) : S_OK;
        }
    };

    // Command allocators reused once their submission has retired.
    struct CommandListPool
    {
        struct Entry
        {
            Microsoft::WRL::ComPtr<ID3D12CommandAllocator> allocator;
            Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> list;
            UINT64 retires{}; // fence value; UINT64_MAX while recording
        };

        Microsoft::WRL::ComPtr<ID3D12Device> device;
        D3D12_COMMAND_LIST_TYPE type{ D3D12_COMMAND_LIST_TYPE_DIRECT };
        std::vector<Entry> entries;
        std::optional<std::size_t> open;

        HRESULT Begin(const FenceTimeline& timeline, ID3D12GraphicsCommandList** list)
        {
            if (!device || !timeline.fence || !list || open) { return E_UNEXPECTED; }
            const UINT64 completed = timeline.fence->GetCompletedValue();
            if (completed == UINT64_MAX) { return DXGI_ERROR_DEVICE_REMOVED; }
            std::size_t index = entries.size();
            for (std::size_t i = 0; i < entries.size(); ++i) {
                if (entries[i].retires <= completed) {
                    index = i;
                    break;
                }
            }
            if (index == entries.size()) {
                if (entries.size() >= 24) {
                    auto oldest = std::min_element(entries.begin(), entries.end(),
                        [](const Entry& a, const Entry& b) { return a.retires < b.retires; });
                    if (const auto hr = timeline.Wait(oldest->retires); FAILED(hr)) { return hr; }
                    index = static_cast<std::size_t>(oldest - entries.begin());
                } else {
                    Entry entry;
                    auto hr = device->CreateCommandAllocator(type, IID_PPV_ARGS(&entry.allocator));
                    if (SUCCEEDED(hr)) {
                        hr = device->CreateCommandList(0, type, entry.allocator.Get(), nullptr, IID_PPV_ARGS(&entry.list));
                    }
                    if (SUCCEEDED(hr)) { hr = entry.list->Close(); }
                    if (FAILED(hr)) { return hr; }
                    entries.push_back(std::move(entry));
                }
            }
            auto& entry = entries[index];
            auto hr = entry.allocator->Reset();
            if (SUCCEEDED(hr)) { hr = entry.list->Reset(entry.allocator.Get(), nullptr); }
            if (FAILED(hr)) { return hr; }
            entry.retires = UINT64_MAX;
            open = index;
            *list = entry.list.Get();
            return S_OK;
        }

        // Closes, executes and signals the timeline after the list.
        HRESULT Submit(ID3D12CommandQueue* queue, FenceTimeline& timeline)
        {
            if (!open || !queue) { return E_UNEXPECTED; }
            auto& entry = entries[*open];
            open.reset();
            auto hr = entry.list->Close();
            if (FAILED(hr)) {
                entry.retires = 0;
                return hr;
            }
            ID3D12CommandList* lists[]{ entry.list.Get() };
            queue->ExecuteCommandLists(1, lists);
            hr = timeline.Signal(queue);
            // Leave retires at UINT64_MAX if Signal failed so an un-fenced allocator is never reused.
            if (SUCCEEDED(hr)) { entry.retires = timeline.value; }
            return hr;
        }

        // Closes an unsubmitted command list and makes its allocator reusable immediately.
        void Discard()
        {
            if (!open) { return; }
            auto& entry = entries[*open];
            open.reset();
            (void)entry.list->Close();
            entry.retires = 0;
        }
    };

    // Sleeps most of the way on a high-resolution timer, then spins.
    // Optional cancel() exits early during flush/fault; poll() runs between timer ticks
    // to sample GPU fence completions without stalling.
    template <class CancelFn, class PollFn>
    inline void HighResWaitUntil(std::chrono::steady_clock::time_point target, CancelFn&& cancel, PollFn&& poll)
    {
        struct WaitTimer
        {
            HANDLE handle{ CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS) };
            ~WaitTimer() { if (handle) { CloseHandle(handle); } }
        };
        static thread_local WaitTimer timer;
        for (;;) {
            poll();
            if (cancel()) { return; }
            const auto remaining = target - std::chrono::steady_clock::now();
            if (remaining <= std::chrono::microseconds(0)) { return; }
            if (remaining > std::chrono::microseconds(1500) && timer.handle) {
                const auto sleepSpan = (std::min)(
                    std::chrono::duration_cast<std::chrono::nanoseconds>(remaining - std::chrono::microseconds(1000)),
                    std::chrono::nanoseconds(5000000)); // 5 ms cap so cancel/poll stay responsive
                LARGE_INTEGER due{};
                due.QuadPart = -sleepSpan.count() / 100;
                if (due.QuadPart < 0 && SetWaitableTimer(timer.handle, &due, 0, nullptr, nullptr, FALSE)) {
                    WaitForSingleObject(timer.handle, INFINITE);
                    continue;
                }
            }
            if (remaining > std::chrono::microseconds(200)) { std::this_thread::yield(); }
        }
    }

    inline void HighResWaitUntil(std::chrono::steady_clock::time_point target)
    {
        HighResWaitUntil(target, [] { return false; }, [] {});
    }
}
