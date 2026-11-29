#pragma once

#include <d3d12.h>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <span>

namespace sl { struct Constants; }

namespace TheosRenderPipeline::ANR
{
    inline constexpr std::uint64_t RuntimeB19Size = 3684832;
    inline constexpr auto RuntimeB19Hash = "194E03A2A1B30A6079E6E229BD514A35CA5EF0B3D736347B440CFD00E9860E27";
    inline constexpr std::uint64_t RuntimeB20Size = 3684136;
    inline constexpr auto RuntimeB20Hash = "138ABE36A55003847DCF2B18C5E208138FB8E542B263CFEEB36613F362CEE6F6";
    inline constexpr unsigned MaxPhases = 5;

    constexpr bool ValidMultiplier(long multiplier)
    {
        return multiplier >= 2 && multiplier <= static_cast<long>(MaxPhases + 1);
    }

    struct Inputs
    {
        ID3D12Resource* real{};
        ID3D12Resource* hudless{};
        ID3D12Resource* ui{};
        ID3D12Resource* depth{};
        ID3D12Resource* motion{};
        bool hdr10{};
    };

    struct Decision
    {
        unsigned phases{};
        bool reset{};
        bool bypass{};
        bool imageCut{};
    };

    inline Decision SelectPhases(unsigned count, bool reset, bool imageCut, std::span<const std::uint32_t> words)
    {
        bool bypass = false;
        for (auto word : words) { bypass |= (word & 0xffu) != 0; }
        return { !reset && !bypass && !imageCut && words.size() == count && count <= MaxPhases ? count : 0u,
            reset, bypass, imageCut };
    }

    // Drives the verified ANR NGX runtime for one D3D12 device. Record reads
    // caller-owned private slot textures directly (no internal backbuffer copy);
    // ResolveAfterRetirement is legal only after its submission fence retires.
    class Presenter
    {
    public:
        Presenter();
        ~Presenter();
        Presenter(const Presenter&) = delete;
        Presenter& operator=(const Presenter&) = delete;

        bool Open(ID3D12Device* device, const std::filesystem::path& dll, unsigned multiplier);
        bool Record(ID3D12GraphicsCommandList* list, const Inputs& inputs, const sl::Constants& camera, unsigned frameId);
        Decision ResolveAfterRetirement();
        void Skip();
        bool Pending() const;
        bool Ready() const;
        const char* Status() const;
        unsigned PhaseCount() const;
        ID3D12Resource* Phase(unsigned index) const;
        bool ReleaseAfterRetirement();
        bool SetMultiplierAfterRetirement(unsigned multiplier);

    private:
        struct State;
        std::unique_ptr<State> state_;
    };
}
