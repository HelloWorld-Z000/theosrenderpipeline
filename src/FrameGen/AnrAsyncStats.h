#pragma once

#include "AnrDisplayWindow.h"
#include "AnrFlipMetering.h"
#include "AnrPresenter.h"

#include <dxgi1_4.h>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <format>
#include <string>
#include <vector>

namespace TheosRenderPipeline::ANR
{
    void SetAsyncLog(void (*sink)(const std::string&));
    void WriteAsyncLogLine(const std::string& line);

    template <class... Args>
    inline void AsyncLog(std::format_string<Args...> text, Args&&... values)
    {
        WriteAsyncLogLine(std::format(text, std::forward<Args>(values)...));
    }

    // Telemetry and 5-second diagnostic summary for the async ANR presenting thread.
    class AsyncStats
    {
    public:
        using Clock = std::chrono::steady_clock;

        void SetRuntimeDirectory(std::filesystem::path directory) { runtimeDirectory_ = std::move(directory); }
        void SetDescription(std::string description) { description_ = std::move(description); }

        // Called from the render thread inside AcquireReal.
        void RecordAcquireWait(double ms);

        // Called from the pacing thread.
        void ObserveEvalWait(double ms) { if (ms > 0.0) { evalWaits_.samples.push_back(ms); } }
        void ObserveCopyGpuWait(double ms) { if (ms >= 0.0) { copyGpuWaits_.samples.push_back(ms); } }
        void ObserveHeldLatency(double ms) { heldLatency_.samples.push_back(ms); }
        void ObservePresent(IDXGISwapChain3* chain, DisplayWindow::Kind kind, double callMs,
            bool isOccluded, Clock::time_point end);
        void ObserveBatchComplete(const Decision& decision, double intervalMs, double tighten,
            const FlipMeteringSnapshot& flipMetering, Clock::time_point now);
        void MarkWindow(double afterSeconds);

    private:
        struct Interval
        {
            std::vector<double> samples;
            double Percentile(double p);
        };

        void RestartWindow(Clock::time_point now);

        std::filesystem::path runtimeDirectory_;
        std::string description_{ "game GPU" };
        bool providerLogged_{};
        unsigned providerTries_{};
        std::atomic<double> acquireWaitMs_{};
        std::atomic<double> acquireWaitMaxMs_{};
        std::atomic<long long> markAt_{};
        Clock::time_point windowStart_{};
        Clock::time_point previousPresent_{};
        bool wasOccluded_{};
        DisplayWindow display_;
        Interval presentGaps_;
        Interval evalWaits_;
        Interval copyGpuWaits_;
        Interval heldLatency_;
        unsigned windowPackets_{};
        unsigned windowGenerated_{};
        unsigned windowReal_{};
        unsigned windowResets_{};
        unsigned windowBypasses_{};
        unsigned windowImageCuts_{};
        double windowPresentMs_{};
        double windowPresentMaxMs_{};
    };
}
