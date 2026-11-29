#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <limits>

namespace TheosRenderPipeline::ANR
{
    // SDR scene signature shared with the private replay and sampled on the GPU in-game.
    class CutGuard
    {
    public:
        static constexpr int columns = 32;
        static constexpr int rows = 18;
        static constexpr int panRange = 2;
        using Tile = std::array<float, 3>;
        using Signature = std::array<Tile, columns * rows>;

        struct Score
        {
            bool tested{};
            bool cut{};
            float error{};
            float changed{};
            int shiftX{};
            int shiftY{};
        };

        static Score Compare(const Signature& previous, const Signature& current)
        {
            const auto contrast = [](const Signature& image) {
                Tile sum{}, squared{};
                for (const Tile& tile : image) {
                    for (int c = 0; c < 3; ++c) {
                        sum[c] += tile[c];
                        squared[c] += tile[c] * tile[c];
                    }
                }
                const auto count = float(image.size());
                float spatialVariance{};
                for (int c = 0; c < 3; ++c) {
                    const float mean = sum[c] / count;
                    spatialVariance += (std::max)(0.0f, squared[c] / count - mean * mean);
                }
                return std::sqrt(spatialVariance / 3);
            };
            // Leave near-uniform images to explicit resets and provider bypass. Use
            // RGB spatial variation so low luma contrast cannot hide a coloured cut.
            if (contrast(previous) < 0.025f || contrast(current) < 0.025f) {
                return {};
            }

            Score best{ true, false, std::numeric_limits<float>::infinity() };
            for (int dy = -panRange; dy <= panRange; ++dy) {
                for (int dx = -panRange; dx <= panRange; ++dx) {
                    auto score = CompareShifted(previous, current, dx, dy);
                    if (score.error < best.error) {
                        best = score;
                    }
                }
            }
            best.cut = best.error > 0.12f && best.changed >= 0.50f;
            return best;
        }

    private:
        static Score CompareShifted(const Signature& previous, const Signature& current, int dx, int dy)
        {
            constexpr int tiles = (rows - 2 * panRange) * (columns - 2 * panRange);
            constexpr float components = tiles * 3.0f;
            float sumA{}, sumB{}, sumAA{}, sumAB{};
            for (int y = panRange; y < rows - panRange; ++y) {
                for (int x = panRange; x < columns - panRange; ++x) {
                    const auto& a = previous[(y + dy) * columns + x + dx];
                    const auto& b = current[y * columns + x];
                    for (int c = 0; c < 3; ++c) {
                        sumA += a[c];
                        sumB += b[c];
                        sumAA += a[c] * a[c];
                        sumAB += a[c] * b[c];
                    }
                }
            }
            // A common positive gain and offset absorbs an overall exposure change.
            // Different gains per channel would also absorb a scene's colour changes.
            const float variance = sumAA - sumA * sumA / components;
            const float covariance = sumAB - sumA * sumB / components;
            const float gain = variance > 0.001f ? std::clamp(covariance / variance, 0.25f, 4.0f) : 1.0f;
            const float offset = (sumB - gain * sumA) / components;
            float errorSquared{};
            unsigned changed{};
            for (int y = panRange; y < rows - panRange; ++y) {
                for (int x = panRange; x < columns - panRange; ++x) {
                    const auto& a = previous[(y + dy) * columns + x + dx];
                    const auto& b = current[y * columns + x];
                    float difference{};
                    for (int c = 0; c < 3; ++c) {
                        const float delta = b[c] - std::clamp(gain * a[c] + offset, 0.0f, 1.0f);
                        errorSquared += delta * delta;
                        difference += std::abs(delta);
                    }
                    changed += difference > 3 * 0.11f;
                }
            }
            return { true, false, std::sqrt(errorSquared / components), float(changed) / tiles, dx, dy };
        }
    };
}
