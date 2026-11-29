#pragma once

#include "AnrFlipMetering.h"
#include "AnrPresenter.h"

#include <d3d12.h>
#include <dxgi1_4.h>
#include <sl_consts.h>

#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>

namespace TheosRenderPipeline::ANR
{
    // What the render thread knows about one finished frame.
    struct AsyncFrame
    {
        sl::Constants camera{};
        unsigned frameId{};
        std::uint64_t transitionEpoch{};
        bool generate{}; // false: present the real frame only
        bool hdr10{};
    };

    struct AsyncSnapshot
    {
        unsigned lastBatch{}; // presents in the last finished batch, real included
        bool generating{};
        bool companion{};
        HRESULT fault{ S_OK };
        FlipMeteringSnapshot flipMetering{};
        std::uint64_t presentedBatches{};
        std::uint64_t presentedOutputs{};
    };

    // Where the presenting thread's log lines go; null discards them.
    void SetAsyncLog(void (*sink)(const std::string&));

    // ANR on its own presenting thread and queue. The render thread finishes the
    // real frame into a private slot, snapshots the guides beside it, signals
    // its queue and returns. The evaluator thread waits for that signal on the
    // GPU, evaluates ANR, checks every bypass word and the cut test, and hands
    // approved phases to the pacing thread. Nothing from a batch is shown until
    // the whole batch is approved.
    //
    // With a companion adapter the slot crosses PCIe once through a shared
    // cross-adapter buffer, ANR runs on the companion and the swapchain lives on
    // the companion's queue, so no image returns to the game GPU. "loopback"
    // runs that transport on the game GPU itself, for testing.
    class AsyncPresenter
    {
    public:
        AsyncPresenter();
        ~AsyncPresenter();
        AsyncPresenter(const AsyncPresenter&) = delete;
        AsyncPresenter& operator=(const AsyncPresenter&) = delete;

        // Creates the presenting device and queue and opens ANR on it. The caller
        // has verified the runtime image.
        HRESULT Open(ID3D12Device* game, const std::filesystem::path& runtime, unsigned multiplier,
            const std::wstring& companion);
        // The swapchain must be created on this queue.
        ID3D12CommandQueue* Queue() const;
        // Starts the evaluator and pacing threads on the native swapchain.
        HRESULT Attach(IDXGISwapChain3* chain);
        bool Attached() const;

        // Render thread, once per frame and in this order. AcquireReal waits for a
        // free slot; that wait is the back-pressure that paces the game.
        ID3D12Resource* AcquireReal(const D3D12_RESOURCE_DESC& native);
        HRESULT RecordInputs(ID3D12GraphicsCommandList* list, const Inputs& guides);
        void Stage(ID3D12Fence* fence, UINT64 value, const AsyncFrame& frame);
        HRESULT Present(UINT sync, UINT flags);
        // Serialized against the pacing thread's swapchain Presents.
        HRESULT TestPresent();
        HRESULT SetColorSpace1(DXGI_COLOR_SPACE_TYPE colorSpace);
        HRESULT GetFullscreenState(BOOL* fullscreen, IDXGIOutput** target);

        // Waits for the worker threads and GPU work, and drops swapchain buffers.
        // Required before ResizeBuffers, HDR reallocation and release.
        HRESULT Flush();
        // Flush, then drop the swapchain itself so the presenter can be released.
        HRESULT Detach();

        void RequestMultiplier(unsigned multiplier);
        // Minimum interval between consecutive presented outputs (0 disables the cap).
        void SetOutputFrameLimitUs(std::uint32_t microseconds);
        // Pacing factor constants: per-batch fall while behind, rise otherwise, floor.
        void SetPacing(double down, double up, double floor);
        // Also space presents by time when the sync interval is not 0.
        void SetPaceVSync(bool enabled);
        // Enable NVIDIA driver flip metering (NvAPI_D3D12_SetFlipConfig) when sync == 0.
        void SetFlipMetering(bool enabled);
        void SetTransitionEpoch(std::uint64_t epoch);
        bool FlipMeteringEnabled() const;
        bool CanAutoMeter() const;
        // Treat a batch that waited for pacing as pacing being behind (default on).
        void SetLagCatchUp(bool enabled);
        // Multiplier from which ANR evaluates on its own queue (0: never).
        void SetSeparateEvaluationFrom(unsigned multiplier);
        // Restarts the 5-second statistics window this many seconds from now.
        void MarkWindow(double afterSeconds);

        AsyncSnapshot Snapshot() const;
        std::string Status() const;

    private:
        struct State;
        std::unique_ptr<State> state_;
    };
}
