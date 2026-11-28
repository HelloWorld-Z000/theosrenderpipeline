#pragma once

#include <algorithm>
#include <array>
#include <cstdint>

namespace TheosRenderPipeline::ANR
{
    // How long each presented image stayed on screen, from DXGI frame statistics
    // sampled after every Present. A sample names the newest displayed present and
    // the refresh it appeared on; two samples for consecutive presents give the
    // earlier one's time on screen. Presents the sampling missed are counted, not
    // guessed. This is the compositor's account of the display, not a camera's.
    struct DisplayWindow
    {
        enum Kind : unsigned { Generated, Real, Kinds };
        static constexpr unsigned Buckets = 6; // 0..4 refreshes, then 5 or more

        struct Held
        {
            std::array<unsigned, Buckets> refreshes{};
            unsigned count{}, timed{};
            double ms{}, maxMs{};
        };
        std::array<Held, Kinds> held{};
        unsigned unsampled{}, disjoint{};

        void Submitted(std::uint32_t presentId, Kind kind)
        {
            kinds_[presentId % kinds_.size()] = static_cast<std::uint8_t>(kind);
        }

        void Sample(std::uint32_t presentId, std::uint32_t presentRefresh, std::uint32_t syncRefresh,
            std::int64_t syncTicks, std::int64_t ticksPerSecond)
        {
            if (have_ && presentId == last_.presentId) { return; }
            if (have_ && presentId < last_.presentId) {
                Disjoint();
            } else if (have_ && presentId == last_.presentId + 1) {
                auto& entry = held[kinds_[last_.presentId % kinds_.size()] == Generated ? Generated : Real];
                const std::uint32_t heldRefreshes =
                    presentRefresh >= last_.presentRefresh ? presentRefresh - last_.presentRefresh : 0u;
                ++entry.refreshes[(std::min)(heldRefreshes, Buckets - 1)];
                ++entry.count;
                // The sync time belongs to the present only when both name the same refresh
                // and both QPC timestamps are non-zero (DXGI can report 0 on startup/disjoint).
                if (last_.timed && presentRefresh == syncRefresh && ticksPerSecond > 0 &&
                    last_.syncTicks > 0 && syncTicks >= last_.syncTicks) {
                    const double ms = 1000.0 * static_cast<double>(syncTicks - last_.syncTicks) / static_cast<double>(ticksPerSecond);
                    ++entry.timed;
                    entry.ms += ms;
                    entry.maxMs = (std::max)(entry.maxMs, ms);
                }
            } else if (have_) {
                unsampled += presentId - last_.presentId - 1;
            }
            last_ = { presentId, presentRefresh, syncTicks, presentRefresh == syncRefresh && syncTicks > 0 };
            have_ = true;
        }

        // Statistics restarted (mode change, occlusion): the next sample starts a new run.
        void Disjoint() { ++disjoint; have_ = false; }
        void RestartCounts() { held = {}; unsampled = disjoint = 0; }

    private:
        struct Last
        {
            std::uint32_t presentId{}, presentRefresh{};
            std::int64_t syncTicks{};
            bool timed{};
        };
        std::array<std::uint8_t, 256> kinds_{};
        Last last_{};
        bool have_{};
    };
}
