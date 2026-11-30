#pragma once

#include "AnrAsyncPresenter.h"
#include "AnrRuntimeProbe.h"
#include "SourceDLSSGInterop.h"

#include <d3d12.h>
#include <dxgi1_4.h>
#include <sl_consts.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>

namespace TheosRenderPipeline::ANR
{
    enum class InputReuseOverride : int
    {
        Auto = 0,
        GpuWait = 1,
        CpuDrain = 2,
    };

    constexpr bool ShouldUseGpuInputReuse(unsigned multiplier, bool enabled, bool companion,
        bool neuralActive, InputReuseOverride overrideMode) noexcept
    {
        switch (overrideMode) {
        case InputReuseOverride::GpuWait: return true;
        case InputReuseOverride::CpuDrain: return false;
        default:
            // GPU fence wait (one frame in flight) wins at x2-x3, with a companion GPU,
            // when ANR is off, and at x4-x6 when Neural Rendering is active (avoids a
            // ~6 ms per-frame CPU drain stall). Keep CPU drain for x4-x6 without NR,
            // where 75+ FPS workloads saturate ANR's Vulkan queue under GPU wait.
            return !enabled || companion || neuralActive || multiplier <= 3;
        }
    }

    struct HostConfig
    {
        std::filesystem::path dll;
        long multiplier{ 2 };
        bool flipMetering{ true };
    };

    // High-level controller owned by SourceDLSSG::Backend.
    // Encapsulates runtime discovery/verification, async presenter lifecycle, input recording,
    // and input-reuse retirement policy.
    class Host
    {
    public:
        void Configure(const HostConfig& config, bool startupAttempted);

        void EnsureRuntimeChecked(bool forceRefresh = false);
        bool RuntimeAvailable() const { return runtimeProbe_.Available(); }
        bool RuntimeLoaded() const { return loaded_; }
        bool SupportsHDR10() const { return hdr10_; }
        std::string RuntimeSummary() const { return runtimeProbe_.summary; }
        std::string RuntimeRejection() const { return runtimeProbe_.rejectionReason; }

        bool Enabled() const { return requested_.load(std::memory_order_relaxed); }
        void SetEnabled(bool enabled) { requested_.store(enabled, std::memory_order_relaxed); }

        unsigned RequestedMultiplier() const { return multiplier_.load(std::memory_order_relaxed); }
        void RequestMultiplier(unsigned multiplier);

        // Startup & live provider switch lifecycle.
        bool TryOpenForStartup(ID3D12Device* device, bool providerIsANR, std::string& outStatus);
        bool PreflightSwitch(std::string& outStatus);
        HRESULT OpenForSwitch(ID3D12Device* device);
        HRESULT Attach(IDXGISwapChain* native);
        HRESULT Flush();
        HRESULT Detach();
        void ReleaseAfterDetach();
        void ResetSessionTracking();

        bool Active() const { return presenter_ != nullptr; }
        ID3D12CommandQueue* Queue() const { return presenter_ ? presenter_->Queue() : nullptr; }
        // Three: a two-buffer chain made Present wait (x4 77.8 -> 83.6 FPS, LoreRim 2026-11-24).
        UINT NativeBufferCount() const { return presenter_ ? 3u : 2u; }
        bool Generating() const { return presenter_ && presenter_->Snapshot().generating; }
        AsyncSnapshot Snapshot() const { return presenter_ ? presenter_->Snapshot() : AsyncSnapshot{}; }
        std::uint64_t Epoch() const { return epoch_.load(std::memory_order_relaxed); }
        unsigned EffectiveMultiplier() const
        {
            return presenter_ ? (std::max)(presenter_->Snapshot().lastBatch, 1u) : 1u;
        }
        std::string Status() const { return presenter_ ? presenter_->Status() : std::string{}; }

        void SetOutputFrameLimitUs(std::uint32_t microseconds);
        void SetFlipMetering(bool enabled);
        void AdvanceTransitionEpoch();
        bool FlipMeteringEnabled() const { return flipMetering_.load(std::memory_order_relaxed); }
        bool CanAutoMeter() const { return FlipMeteringEnabled() && presenter_ && presenter_->CanAutoMeter(); }
        FlipMeteringSnapshot FlipMeteringState() const
        {
            return presenter_ ? presenter_->Snapshot().flipMetering : FlipMeteringSnapshot{};
        }

        // Per-frame render-thread operations.
        ID3D12Resource* AcquireTarget(const D3D12_RESOURCE_DESC& native);
        void RecordBeforePresent(ID3D12GraphicsCommandList* list, ID3D12Resource* destination,
            ID3D12Resource* hudless, ID3D12Resource* ui, ID3D12Resource* depth, ID3D12Resource* motion,
            const sl::Constants& camera, unsigned frameId, bool generationAllowed, bool prepared,
            bool hasUI, bool rendererHDR, bool hdrLayersComposed, DXGI_COLOR_SPACE_TYPE outputColorSpace,
            std::string& outStatus);
        void StageAfterSubmit(ID3D12Fence* fence, UINT64 value);
        HRESULT Present(UINT sync, UINT flags);
        HRESULT TestPresent();
        HRESULT SetColorSpace1(IDXGISwapChain3* fallbackChain, DXGI_COLOR_SPACE_TYPE colorSpace);
        HRESULT GetFullscreenState(BOOL* fullscreen, IDXGIOutput** target);

        // Returns true if GPU-wait input reuse ran (check outError for failure);
        // returns false if the caller should perform the standard CPU drain.
        bool TryGpuInputReuse(SourceDLSSG::Interop& interop, bool providerSwitchPending,
            bool neuralActive, InputReuseOverride labOverride, bool labOverlapNextFrame,
            HRESULT& outError, const char*& outStage);

    private:
        HRESULT OpenPresenter(ID3D12Device* device);

        std::filesystem::path dll_;
        std::atomic<unsigned> multiplier_{ 2 };
        std::atomic<bool> requested_{};
        std::atomic<bool> flipMetering_{ true };
        std::atomic<std::uint64_t> transitionEpoch_{ 0 };
        std::atomic<std::uint64_t> epoch_{ 0 };
        std::optional<bool> gpuWaitActive_;
        std::optional<bool> overlapActive_;
        std::array<std::uint64_t, static_cast<std::size_t>(SourceDLSSG::Work::Count)> previousFrame_{};

        bool runtimeChecked_{};
        RuntimeProbeResult runtimeProbe_{};
        bool hdr10_{};
        bool loaded_{};

        std::unique_ptr<AsyncPresenter> presenter_;
        AsyncFrame stagedFrame_{};
    };
}
