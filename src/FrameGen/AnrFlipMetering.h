#pragma once

#include <Windows.h>
#include <d3d12.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <mutex>

namespace TheosRenderPipeline::ANR
{
    // NV_FLIP_CONFIG_V2 (Streamline 2.14.1 external/nvapi/nvapi.h);
    // version = MAKE_NVAPI_VERSION(NV_FLIP_CONFIG_V2, 2).
    struct NvFlipConfigV2
    {
        UINT version{};
        UINT nFramesPerBatch{};
        UINT flipConfigFeedbackMask{};
        UINT nPresentedFramesPerBatch{};
        float timePerBatchMs{};
        float minControlFrameTimeMs{};
    };
    static_assert(sizeof(NvFlipConfigV2) == 24);

    constexpr UINT kFlipConfigVersion2 = static_cast<UINT>(sizeof(NvFlipConfigV2)) | (2u << 16);
    constexpr UINT kMaxFramesPerFlipBatch = 8; // NVAPI_MAX_FRAMES_PER_FLIP_BATCH
    constexpr UINT kNoIndependentFlipMask = 1;
    constexpr std::uint32_t kFlipFailureLimit = 8;
    constexpr unsigned kFlipMinimumSamples = 3;
    constexpr double kFlipGrowthDivisor = 8.0; // Max +12.5% batch-time growth per batch
    // Early-release lead (matches XeFG/Streamline's 2.5 ms, clamped at spacing / 2).
    constexpr double kFlipDefaultLeadMs = 2.5;

    using SetFlipConfigFn = int(__cdecl*)(IUnknown*, UINT, NvFlipConfigV2*);

    struct FlipMeteringSnapshot
    {
        bool resolved{};
        bool probed{};
        bool admitted{};
        bool configured{};
        bool metered{};
        bool refused{};
        bool unsafe{};
        std::uint32_t outputs{};
        std::uint32_t feedback{};
        int lastStatus{};
        double batchMs{};
        std::uint64_t calls{};
        std::uint64_t meteredCalls{};
        std::uint64_t failures{};
        std::uint64_t growthLimited{};
    };

    struct MeteredStepPlan
    {
        std::chrono::steady_clock::time_point deadline{};
        double leadMs{};
        bool capped{};
    };

    // Plans the CPU release time for output `index` (1..outputs-1) inside a hardware-metered batch.
    // The NVIDIA display engine spaces flips at `spacingMs` from output 0's flip; releasing
    // `min(leadMs, spacingMs / 2)` early keeps CPU wakeup/copy jitter off the flip boundary.
    inline bool PlanMeteredStep(std::chrono::steady_clock::time_point anchor, double spacingMs,
        unsigned index, double leadMs, std::chrono::steady_clock::time_point now, MeteredStepPlan& out) noexcept
    {
        if (anchor == std::chrono::steady_clock::time_point{} || spacingMs <= 0.0 || index < 1 || leadMs < 0.0) {
            return false;
        }
        const double usedLeadMs = (std::min)(leadMs, spacingMs * 0.5);
        const auto toDuration = [](double ms) {
            return std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                std::chrono::duration<double, std::milli>(ms));
        };
        auto deadline = anchor + toDuration(spacingMs * static_cast<double>(index) - usedLeadMs);
        const auto cap = now + toDuration(spacingMs);
        const bool capped = deadline > cap;
        if (capped) { deadline = cap; }
        out = { deadline, usedLeadMs, capped };
        return true;
    }

    namespace detail
    {
        inline int InvokeSetFlipConfigSEH(SetFlipConfigFn fn, IUnknown* queue, NvFlipConfigV2* config) noexcept
        {
            __try { return fn(queue, 0u, config); }
            __except (EXCEPTION_EXECUTE_HANDLER) { return -9999; }
        }

        // Resolves NvAPI_D3D12_SetFlipConfig once from System32 nvapi64.dll and pins the DLL.
        inline SetFlipConfigFn ResolveSystemSetFlipConfig() noexcept
        {
            static SetFlipConfigFn cached = []() -> SetFlipConfigFn {
                HMODULE nvapi = ::LoadLibraryExW(L"nvapi64.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
                if (!nvapi) { return nullptr; }
                HMODULE pinned{};
                ::GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                    reinterpret_cast<LPCWSTR>(nvapi), &pinned);
                using QueryFn = void*(__cdecl*)(std::uint32_t);
                using InitFn = int(__cdecl*)();
                const auto query = reinterpret_cast<QueryFn>(::GetProcAddress(nvapi, "nvapi_QueryInterface"));
                const auto init = query ? reinterpret_cast<InitFn>(query(0x0150e828u)) : nullptr;
                if (!init || init() != 0) { return nullptr; }
                return reinterpret_cast<SetFlipConfigFn>(query(0xf3148c42u));
            }();
            return cached;
        }
    }

    // Manages NVIDIA driver hardware flip metering on an ANR presenting queue.
    // All mutating calls run on the presenting thread (or after it drains in Flush/Detach).
    // Snapshot() is safe to call from any thread.
    class FlipMeteringController
    {
    public:
        explicit FlipMeteringController(SetFlipConfigFn customFn = nullptr)
            : fn_(customFn), custom_(customFn != nullptr)
        {}

        // Off-only capability probe. Safe to call once on the presenting queue before any enable.
        bool Probe(ID3D12CommandQueue* queue) noexcept
        {
            if (!queue) { return false; }
            if (!custom_ && !fn_) { fn_ = detail::ResolveSystemSetFlipConfig(); }
            std::scoped_lock lock(mutex_);
            state_.resolved = fn_ != nullptr;
            if (state_.probed) { return state_.admitted; }
            state_.probed = true;
            if (!fn_) {
                state_.admitted = false;
                state_.refused = true;
                return false;
            }
            NvFlipConfigV2 probe{ kFlipConfigVersion2, 0u, 0u, 1u, -1.0f, 0.0f };
            const int status = detail::InvokeSetFlipConfigSEH(fn_, queue, &probe);
            ++state_.calls;
            state_.lastStatus = status;
            state_.feedback = probe.flipConfigFeedbackMask;
            if (status != 0) { ++state_.failures; }
            state_.admitted = (status == 0);
            state_.refused = !state_.admitted;
            return state_.admitted;
        }

        // Configures a hardware-metered batch of `outputs` flips over `batchMs`.
        // Returns true if the driver accepted metering AND Independent Flip is active.
        bool ConfigureBatch(ID3D12CommandQueue* queue, unsigned outputs, double batchMs) noexcept
        {
            if (!queue || outputs < 2 || outputs > kMaxFramesPerFlipBatch ||
                !std::isfinite(batchMs) || batchMs < 1.0 || batchMs > 250.0) {
                return false;
            }
            if (!state_.probed) { (void)Probe(queue); }
            std::scoped_lock lock(mutex_);
            if (!fn_ || !state_.admitted || state_.refused || state_.unsafe) { return false; }

            double effectiveBatchMs = batchMs;
            if (state_.configured && state_.outputs == outputs && state_.batchMs > 0.0) {
                const double maxGrowth = state_.batchMs + state_.batchMs / kFlipGrowthDivisor;
                if (effectiveBatchMs > maxGrowth) {
                    effectiveBatchMs = maxGrowth;
                    ++state_.growthLimited;
                }
            }

            NvFlipConfigV2 cfg{
                kFlipConfigVersion2,
                outputs,
                0u,
                outputs,
                static_cast<float>(effectiveBatchMs),
                0.0f
            };
            const int status = detail::InvokeSetFlipConfigSEH(fn_, queue, &cfg);
            ++state_.calls;
            state_.lastStatus = status;
            state_.feedback = cfg.flipConfigFeedbackMask;
            if (status == 0) {
                consecutiveFailures_ = 0;
                state_.configured = true;
                state_.metered = (cfg.flipConfigFeedbackMask & kNoIndependentFlipMask) == 0;
                state_.outputs = outputs;
                state_.batchMs = effectiveBatchMs;
                if (state_.metered) { ++state_.meteredCalls; }
            } else {
                ++state_.failures;
                if (++consecutiveFailures_ >= kFlipFailureLimit) { state_.refused = true; }
                // A failed update does not prove a prior configuration was cleared.
                state_.configured = true;
                state_.metered = false;
            }
            return state_.metered;
        }

        // Explicitly disables driver flip metering on `queue`.
        // Returns false only if an active configuration could not be cleared (latches unsafe).
        bool Disable(ID3D12CommandQueue* queue) noexcept
        {
            std::scoped_lock lock(mutex_);
            if (!state_.configured) {
                state_.metered = false;
                return true;
            }
            if (!fn_ || !queue) {
                state_.unsafe = true;
                state_.metered = false;
                return false;
            }
            NvFlipConfigV2 off{ kFlipConfigVersion2, 0u, 0u, 1u, -1.0f, 0.0f };
            const int status = detail::InvokeSetFlipConfigSEH(fn_, queue, &off);
            ++state_.calls;
            state_.lastStatus = status;
            state_.feedback = off.flipConfigFeedbackMask;
            if (status != 0) {
                ++state_.failures;
                state_.unsafe = true;
                state_.metered = false;
                return false;
            }
            state_.configured = false;
            state_.metered = false;
            state_.outputs = 0;
            state_.batchMs = 0.0;
            return true;
        }

        FlipMeteringSnapshot Snapshot() const noexcept
        {
            std::scoped_lock lock(mutex_);
            return state_;
        }

        bool Configured() const noexcept
        {
            std::scoped_lock lock(mutex_);
            return state_.configured;
        }

        bool CanEnable() const noexcept
        {
            std::scoped_lock lock(mutex_);
            return state_.probed && state_.admitted && !state_.refused && !state_.unsafe;
        }

        bool IsUnsafe() const noexcept
        {
            std::scoped_lock lock(mutex_);
            return state_.unsafe;
        }

        bool CanAutoMeter() const noexcept
        {
            return CanEnable();
        }

    private:
        mutable std::mutex mutex_;
        SetFlipConfigFn fn_{};
        bool custom_{};
        std::uint32_t consecutiveFailures_{};
        FlipMeteringSnapshot state_{};
    };
}
