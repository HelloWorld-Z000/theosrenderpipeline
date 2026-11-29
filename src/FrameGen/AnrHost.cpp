#include "AnrHost.h"

#include "../PluginPaths.h"

#include <PCH.h>

#include <algorithm>

namespace TheosRenderPipeline::ANR
{
    void Host::Configure(const HostConfig& config, bool startupAttempted)
    {
        if (startupAttempted) { return; }
        dll_ = config.dll;
        multiplier_.store(ValidMultiplier(config.multiplier) ? static_cast<unsigned>(config.multiplier) : 2u,
            std::memory_order_relaxed);
        flipMetering_.store(config.flipMetering, std::memory_order_relaxed);
    }

    void Host::EnsureRuntimeChecked(bool forceRefresh)
    {
        if (runtimeChecked_ && !forceRefresh) { return; }
        runtimeProbe_ = ProbeRuntime(dll_, PluginPaths::Directory());
        runtimeChecked_ = true;
        if (!runtimeProbe_.Available() && !runtimeProbe_.rejectionReason.empty()) {
            logger::warn("[ANR] runtime candidate {} rejected: {}",
                PluginPaths::ToUtf8(runtimeProbe_.path), runtimeProbe_.rejectionReason);
        }
    }

    void Host::RequestMultiplier(unsigned multiplier)
    {
        if (ValidMultiplier(multiplier)) {
            multiplier_.store(multiplier, std::memory_order_relaxed);
        }
    }

    HRESULT Host::OpenPresenter(ID3D12Device* device)
    {
        const auto activeMultiplier = RequestedMultiplier();
        SetAsyncLog([](const std::string& text) { logger::info("{}", text); });
        auto candidate = std::make_unique<AsyncPresenter>();
        const auto hr = candidate->Open(device, runtimeProbe_.path, activeMultiplier, {});
        if (FAILED(hr)) { return hr; }
        candidate->SetFlipMetering(flipMetering_.load(std::memory_order_relaxed));
        candidate->SetTransitionEpoch(transitionEpoch_.load(std::memory_order_acquire));
        presenter_ = std::move(candidate);
        hdr10_ = runtimeProbe_.SupportsHDR10();
        loaded_ = true;
        return S_OK;
    }

    bool Host::TryOpenForStartup(ID3D12Device* device, bool providerIsANR, std::string& outStatus)
    {
        EnsureRuntimeChecked();
        const bool wantANR = Enabled() || providerIsANR;
        if (!wantANR) { return false; }
        const bool competing = ::GetModuleHandleW(L"sl.dlss_g.dll") != nullptr;
        if (!ValidMultiplier(RequestedMultiplier())) { RequestMultiplier(2); }
        if (competing) {
            logger::warn("[ANR] Another frame-generation runtime is loaded; skipping ANR startup");
            return false;
        }
        if (!runtimeProbe_.Available()) {
            if (!runtimeProbe_.rejectionReason.empty()) {
                logger::warn("[ANR] Runtime rejected ({}); falling back", runtimeProbe_.rejectionReason);
            } else {
                logger::warn("[ANR] No ANR runtime found in SKSE\\Plugins\\TheosRenderPipeline\\ANR\\; falling back");
            }
            return false;
        }
        const auto hr = OpenPresenter(device);
        if (FAILED(hr)) {
            logger::warn("[ANR] async presenter unavailable (0x{:08X}); falling back", static_cast<unsigned>(hr));
            return false;
        }
        SetEnabled(true);
        outStatus = presenter_->Status();
        logger::info("[ANR] {} | build={} | runtime={}", outStatus, runtimeProbe_.summary,
            PluginPaths::ToUtf8(runtimeProbe_.path));
        return true;
    }

    bool Host::PreflightSwitch(std::string& outStatus)
    {
        EnsureRuntimeChecked(!runtimeProbe_.Available());
        if (!runtimeProbe_.Available()) {
            outStatus = !runtimeProbe_.rejectionReason.empty()
                ? std::format("ANR runtime rejected ({}); current presenter retained", runtimeProbe_.rejectionReason)
                : "No ANR runtime found in SKSE\\Plugins\\TheosRenderPipeline\\ANR\\; current presenter retained";
            logger::warn("[FrameGeneration] {}", outStatus);
            return false;
        }
        return true;
    }

    HRESULT Host::OpenForSwitch(ID3D12Device* device)
    {
        if (!ValidMultiplier(RequestedMultiplier())) { RequestMultiplier(2); }
        SetEnabled(true);
        return OpenPresenter(device);
    }

    HRESULT Host::Attach(IDXGISwapChain* native)
    {
        if (!presenter_ || !native) { return E_INVALIDARG; }
        Microsoft::WRL::ComPtr<IDXGISwapChain3> chain;
        if (FAILED(native->QueryInterface(IID_PPV_ARGS(&chain)))) { return E_NOINTERFACE; }
        const auto hr = presenter_->Attach(chain.Get());
        if (SUCCEEDED(hr)) { epoch_.fetch_add(1, std::memory_order_relaxed); }
        return hr;
    }

    HRESULT Host::Flush()
    {
        return presenter_ ? presenter_->Flush() : S_OK;
    }

    HRESULT Host::Detach()
    {
        return presenter_ ? presenter_->Detach() : S_OK;
    }

    void Host::ReleaseAfterDetach()
    {
        presenter_.reset();
        ResetSessionTracking();
    }

    void Host::ResetSessionTracking()
    {
        previousFrame_ = {};
        gpuWaitActive_.reset();
        overlapActive_.reset();
    }

    void Host::SetOutputFrameLimitUs(std::uint32_t microseconds)
    {
        if (presenter_) { presenter_->SetOutputFrameLimitUs(microseconds); }
    }

    void Host::SetFlipMetering(bool enabled)
    {
        flipMetering_.store(enabled, std::memory_order_relaxed);
        if (presenter_) { presenter_->SetFlipMetering(enabled); }
    }

    void Host::AdvanceTransitionEpoch()
    {
        const auto next = transitionEpoch_.fetch_add(1, std::memory_order_acq_rel) + 1;
        if (presenter_) { presenter_->SetTransitionEpoch(next); }
    }

    ID3D12Resource* Host::AcquireTarget(const D3D12_RESOURCE_DESC& native)
    {
        return presenter_ ? presenter_->AcquireReal(native) : nullptr;
    }

    void Host::RecordBeforePresent(ID3D12GraphicsCommandList* list, ID3D12Resource* destination,
        ID3D12Resource* hudless, ID3D12Resource* ui, ID3D12Resource* depth, ID3D12Resource* motion,
        const sl::Constants& camera, unsigned frameId, bool generationAllowed, bool prepared,
        bool hasUI, bool rendererHDR, bool hdrLayersComposed, DXGI_COLOR_SPACE_TYPE outputColorSpace,
        std::string& outStatus)
    {
        if (!presenter_) { return; }
        presenter_->RequestMultiplier(RequestedMultiplier());
        const bool hdr10 = hdr10_ && rendererHDR && hdrLayersComposed &&
            outputColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
        const bool sdr = outputColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709 &&
            destination && destination->GetDesc().Format == DXGI_FORMAT_R8G8B8A8_UNORM;
        bool generate = Enabled() && generationAllowed && prepared && hasUI && (sdr || hdr10);
        if (generate && FAILED(presenter_->RecordInputs(list, { nullptr, hudless, ui, depth, motion, hdr10 }))) {
            generate = false;
        }
        stagedFrame_ = { camera, frameId, transitionEpoch_.load(std::memory_order_acquire), generate, hdr10 };
        if (auto status = presenter_->Status(); status != outStatus) {
            outStatus = std::move(status);
        }
    }

    void Host::StageAfterSubmit(ID3D12Fence* fence, UINT64 value)
    {
        if (presenter_) { presenter_->Stage(fence, value, stagedFrame_); }
    }

    HRESULT Host::Present(UINT sync, UINT flags)
    {
        return presenter_ ? presenter_->Present(sync, flags) : E_UNEXPECTED;
    }

    HRESULT Host::TestPresent()
    {
        return presenter_ ? presenter_->TestPresent() : E_UNEXPECTED;
    }

    HRESULT Host::SetColorSpace1(IDXGISwapChain3* fallbackChain, DXGI_COLOR_SPACE_TYPE colorSpace)
    {
        if (presenter_ && presenter_->Attached()) {
            return presenter_->SetColorSpace1(colorSpace);
        }
        return fallbackChain ? fallbackChain->SetColorSpace1(colorSpace) : E_UNEXPECTED;
    }

    HRESULT Host::GetFullscreenState(BOOL* fullscreen, IDXGIOutput** target)
    {
        return presenter_ ? presenter_->GetFullscreenState(fullscreen, target) : E_UNEXPECTED;
    }

    bool Host::TryGpuInputReuse(SourceDLSSG::Interop& interop, bool providerSwitchPending,
        bool neuralActive, InputReuseOverride labOverride, bool labOverlapNextFrame,
        HRESULT& outError, const char*& outStage)
    {
        outError = S_OK;
        outStage = nullptr;
        if (!presenter_) { return false; }
        // ANR's presenting threads read only private slot copies, so the next
        // D3D11 frame needs just this frame's render-queue work retired. In GPU-
        // wait mode the GPU waits for it instead of the CPU, and the CPU waits
        // only for the previous frame: one frame in flight.
        const bool companion = presenter_->Snapshot().companion;
        const bool gpuWait = ShouldUseGpuInputReuse(
            RequestedMultiplier(), Enabled(), companion, neuralActive, labOverride);
        const bool deferD3D11 = gpuWait && labOverlapNextFrame;
        const bool gpuWaitChanged = !gpuWaitActive_ || *gpuWaitActive_ != gpuWait;
        const bool overlapChanged = !overlapActive_ || *overlapActive_ != deferD3D11;
        if (gpuWaitChanged || overlapChanged) {
            gpuWaitActive_ = gpuWait;
            overlapActive_ = deferD3D11;
            // Preserve previousFrame_ across overlap toggles while GPU wait stays active.
            if (gpuWaitChanged) { previousFrame_ = {}; }
            logger::info("[ANR] input reuse: {}", !gpuWait
                ? "CPU drain"
                : deferD3D11
                    ? "GPU fence wait (deferred overlap), one frame in flight"
                    : "GPU fence wait, one frame in flight");
        }
        if (!gpuWait || providerSwitchPending) { return false; }

        if (deferD3D11) {
            // Order every lane ahead of the bridge signal on interop's queue so the
            // deferred D3D11 wait at BeforeSharedWrites covers all host readers.
            for (std::size_t lane = 0; lane < previousFrame_.size(); ++lane) {
                const auto work = static_cast<SourceDLSSG::Work>(lane);
                if (work == SourceDLSSG::Work::FrameGeneration) { continue; }
                if (const auto hr = interop.WaitD3D12(work); FAILED(hr)) {
                    outError = hr;
                    outStage = "ANR queue lane order";
                    return true;
                }
            }
        }
        if (const auto hr = interop.WaitForInputReaders(nullptr, 0, false, deferD3D11); FAILED(hr)) {
            outError = hr;
            outStage = "ANR queue bridge";
            return true;
        }
        for (std::size_t lane = 0; lane < previousFrame_.size(); ++lane) {
            const auto work = static_cast<SourceDLSSG::Work>(lane);
            if (!deferD3D11) {
                if (const auto hr = interop.WaitD3D11(work); FAILED(hr)) {
                    outError = hr;
                    outStage = "ANR input reuse GPU wait";
                    return true;
                }
            }
            if (const auto hr = interop.WaitRetired(work, previousFrame_[lane]); FAILED(hr)) {
                outError = hr;
                outStage = "ANR previous frame retirement";
                return true;
            }
            previousFrame_[lane] = interop.LastValue(work);
        }
        return true;
    }
}
