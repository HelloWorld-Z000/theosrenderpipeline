#include "AnrAsyncStats.h"

#include "../PluginPaths.h"

#include <Windows.h>

#include <algorithm>
#include <fstream>
#include <vector>

namespace TheosRenderPipeline::ANR
{
    namespace
    {
        std::atomic<void (*)(const std::string&)> gLogSink{};

        std::int64_t CachedQpcFrequency()
        {
            static const std::int64_t frequency = [] {
                LARGE_INTEGER value{};
                QueryPerformanceFrequency(&value);
                return value.QuadPart;
            }();
            return frequency;
        }

        // Once generation runs, copies the lines of ANR's newest log that say which GPU,
        // Vulkan device and convolution path it chose, plus its warnings and errors.
        bool LogProviderDevice(const std::filesystem::path& directory, bool last)
        {
            try {
                std::error_code error;
                std::filesystem::path newest;
                std::filesystem::file_time_type newestTime{};
                for (const auto& entry : std::filesystem::directory_iterator(directory, error)) {
                    const auto name = entry.path().filename().wstring();
                    if (!name.starts_with(L"nr_fg-") || entry.path().extension() != L".log") { continue; }
                    const auto time = entry.last_write_time(error);
                    if (!error && (newest.empty() || time > newestTime)) {
                        newest = entry.path();
                        newestTime = time;
                    }
                }
                if (newest.empty()) {
                    if (last) { AsyncLog("[ANR provider] no nr_fg log next to the runtime"); }
                    return last;
                }
                std::ifstream in(newest);
                std::string line;
                std::vector<std::string> lines;
                bool gpu{};
                constexpr auto npos = std::string::npos;
                while (lines.size() < 20 && std::getline(in, line)) {
                    const bool wanted = line.find("] GPU") != npos || line.find("Vulkan device") != npos ||
                        line.find("Vulkan v") != npos || line.find("] program ") != npos ||
                        line.find("[error]") != npos || line.find("[warn") != npos || line.find("[critical]") != npos;
                    if (!wanted) { continue; }
                    if (const auto program = line.find("] program "), programs = line.find("\\programs\\");
                        program != npos && programs != npos && programs > program) {
                        line.erase(program + 10, programs + 10 - (program + 10));
                    }
                    if (const auto at = line.find(" ("); at != npos && line.find("NRI: ") != npos) {
                        line.resize(at);
                    }
                    gpu = gpu || line.find("] GPU: ") != npos;
                    lines.push_back(line.substr(0, 320));
                }
                if (!gpu && !last) { return false; }
                for (const auto& text : lines) { AsyncLog("[ANR provider] {}", text); }
                AsyncLog("[ANR provider] from {}{}", PluginPaths::ToUtf8(newest.filename()),
                    gpu ? "" : " (no GPU line yet)");
                return true;
            } catch (...) {
                AsyncLog("[ANR provider] ANR's log could not be read");
                return true;
            }
        }
    }

    void SetAsyncLog(void (*sink)(const std::string&))
    {
        gLogSink.store(sink, std::memory_order_relaxed);
    }

    void WriteAsyncLogLine(const std::string& line)
    {
        if (auto* sink = gLogSink.load(std::memory_order_relaxed)) {
            sink(line);
        }
    }

    double AsyncStats::Interval::Percentile(double p)
    {
        if (samples.empty()) { return 0.0; }
        const auto at = static_cast<std::size_t>(p * static_cast<double>(samples.size() - 1));
        std::nth_element(samples.begin(), samples.begin() + static_cast<std::ptrdiff_t>(at), samples.end());
        return samples[at];
    }

    void AsyncStats::RecordAcquireWait(double ms)
    {
        for (double cur = acquireWaitMs_.load(std::memory_order_relaxed);
            !acquireWaitMs_.compare_exchange_weak(cur, cur + ms, std::memory_order_relaxed);) {}
        for (double cur = acquireWaitMaxMs_.load(std::memory_order_relaxed);
            ms > cur && !acquireWaitMaxMs_.compare_exchange_weak(cur, ms, std::memory_order_relaxed);) {}
    }

    void AsyncStats::ObservePresent(IDXGISwapChain3* chain, DisplayWindow::Kind kind, double callMs,
        bool isOccluded, Clock::time_point end)
    {
        if (isOccluded) {
            if (!wasOccluded_) { display_.Disjoint(); }
            wasOccluded_ = true;
            previousPresent_ = {};
        } else if (wasOccluded_) {
            wasOccluded_ = false;
            previousPresent_ = {};
        }
        windowPresentMs_ += callMs;
        windowPresentMaxMs_ = (std::max)(windowPresentMaxMs_, callMs);
        if (!isOccluded && previousPresent_ != Clock::time_point{}) {
            presentGaps_.samples.push_back(std::chrono::duration<double, std::milli>(end - previousPresent_).count());
        }
        if (!isOccluded) { previousPresent_ = end; }
        (kind == DisplayWindow::Generated ? windowGenerated_ : windowReal_)++;
        if (!chain) { return; }
        UINT id{};
        DXGI_FRAME_STATISTICS statistics{};
        if (SUCCEEDED(chain->GetLastPresentCount(&id))) {
            display_.Submitted(id, kind);
            const auto queried = chain->GetFrameStatistics(&statistics);
            if (queried == DXGI_ERROR_FRAME_STATISTICS_DISJOINT) {
                display_.Disjoint();
            } else if (SUCCEEDED(queried)) {
                display_.Sample(statistics.PresentCount, statistics.PresentRefreshCount,
                    statistics.SyncRefreshCount, statistics.SyncQPCTime.QuadPart, CachedQpcFrequency());
            }
        }
    }

    void AsyncStats::MarkWindow(double afterSeconds)
    {
        const auto at = Clock::now() + std::chrono::duration_cast<Clock::duration>(
            std::chrono::duration<double>(afterSeconds));
        markAt_.store(at.time_since_epoch().count(), std::memory_order_relaxed);
    }

    void AsyncStats::RestartWindow(Clock::time_point now)
    {
        display_.RestartCounts();
        presentGaps_.samples.clear();
        evalWaits_.samples.clear();
        copyGpuWaits_.samples.clear();
        heldLatency_.samples.clear();
        windowPackets_ = windowGenerated_ = windowReal_ = 0;
        windowResets_ = windowBypasses_ = windowImageCuts_ = 0;
        windowPresentMs_ = windowPresentMaxMs_ = 0.0;
        acquireWaitMs_.store(0.0, std::memory_order_relaxed);
        acquireWaitMaxMs_.store(0.0, std::memory_order_relaxed);
        windowStart_ = now;
    }

    void AsyncStats::ObserveBatchComplete(const Decision& decision, double intervalMs, double tighten,
        const FlipMeteringSnapshot& flipMetering, Clock::time_point now)
    {
        ++windowPackets_;
        windowResets_ += decision.reset;
        windowBypasses_ += decision.bypass;
        windowImageCuts_ += decision.imageCut;

        if (windowStart_ == Clock::time_point{}) {
            windowStart_ = now;
            return;
        }
        if (const auto mark = markAt_.load(std::memory_order_relaxed); mark && now.time_since_epoch().count() >= mark) {
            markAt_.store(0, std::memory_order_relaxed);
            RestartWindow(now);
            AsyncLog("[ANR async] window restarted");
            return;
        }
        if (now - windowStart_ < std::chrono::seconds(5)) { return; }
        if (!providerLogged_ && windowGenerated_) {
            providerLogged_ = LogProviderDevice(runtimeDirectory_, ++providerTries_ >= 12);
        }
        const double seconds = std::chrono::duration<double>(now - windowStart_).count();
        const auto formatHeld = [](const DisplayWindow::Held& h) {
            const auto& r = h.refreshes;
            return std::format("n={} refreshes 0:{} 1:{} 2:{} 3:{} 4:{} 5+:{} mean={:.2f} max={:.2f} ms",
                h.count, r[0], r[1], r[2], r[3], r[4], r[5], h.timed ? h.ms / h.timed : 0.0, h.maxMs);
        };
        const double median = presentGaps_.Percentile(0.5);
        unsigned longGaps{};
        for (const double gap : presentGaps_.samples) { longGaps += gap > 1.5 * median; }
        const unsigned totalPresents = windowGenerated_ + windowReal_;
        const char* meterLabel = flipMetering.unsafe ? "unsafe"
            : flipMetering.refused ? "unavailable"
            : flipMetering.metered ? "active"
            : flipMetering.configured ? "no-iflip"
            : flipMetering.admitted ? "idle" : "unprobed";
        AsyncLog("[ANR async] {} | frames={} ({:.1f} fps) pacing interval={:.2f} ms x{:.2f} flipMeter={} ({} batches) generated={} real={} presents/s={:.1f} | eval wait p50={:.2f} p99={:.2f} ms | copy gpu p50={:.2f} p99={:.2f} max={:.2f} ms | "
            "present gaps p50={:.2f} p95={:.2f} p99={:.2f} max={:.2f} ms, over 1.5x median={} | Present call avg={:.2f} max={:.2f} ms | "
            "render-thread slot wait avg={:.2f} max={:.2f} ms | hand-off to real Present p50={:.2f} p99={:.2f} ms | cuts reset={} bypass={} imageCut={}",
            description_, windowPackets_, windowPackets_ / seconds, intervalMs, tighten, meterLabel, flipMetering.meteredCalls, windowGenerated_, windowReal_,
            totalPresents / seconds, evalWaits_.Percentile(0.5), evalWaits_.Percentile(0.99),
            copyGpuWaits_.Percentile(0.5), copyGpuWaits_.Percentile(0.99), copyGpuWaits_.Percentile(1.0),
            median, presentGaps_.Percentile(0.95), presentGaps_.Percentile(0.99), presentGaps_.Percentile(1.0), longGaps,
            totalPresents ? windowPresentMs_ / totalPresents : 0.0, windowPresentMaxMs_,
            windowPackets_ ? acquireWaitMs_.exchange(0.0, std::memory_order_relaxed) / windowPackets_ : 0.0,
            acquireWaitMaxMs_.exchange(0.0, std::memory_order_relaxed),
            heldLatency_.Percentile(0.5), heldLatency_.Percentile(0.99),
            windowResets_, windowBypasses_, windowImageCuts_);
        AsyncLog("[ANR async display] generated {} | real {} | unsampled={} disjoint={}",
            formatHeld(display_.held[DisplayWindow::Generated]),
            formatHeld(display_.held[DisplayWindow::Real]),
            display_.unsampled, display_.disjoint);
        RestartWindow(now);
    }
}
