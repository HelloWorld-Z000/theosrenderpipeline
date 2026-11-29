#include "FrameTelemetry.h"
#include "FrameGen/AnrCutGuard.h"
#include "FrameGen/AnrD3D12Primitives.h"
#include "FrameGen/AnrDisplayWindow.h"
#include "FrameGen/AnrFlipMetering.h"
#include "FrameGen/AnrHost.h"
#include "FrameGen/AnrPresenter.h"
#include "FrameGen/AnrRuntimeProbe.h"
#include "FrameGen/AnrSceneSignature.h"
#include "FrameGen/ResearchNgxParameters.h"

#include <dxgi1_4.h>
#include <wrl/client.h>

#include <array>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <vector>

using namespace TheosRenderPipeline;
using namespace TheosRenderPipeline::ANR;

namespace
{
    void Require(bool condition, const char* message)
    {
        if (!condition) {
            std::fprintf(stderr, "FAIL: %s\n", message);
            std::exit(1);
        }
    }

    CutGuard::Signature MakeGradient(float shift)
    {
        CutGuard::Signature sig{};
        for (int y = 0; y < CutGuard::rows; ++y) {
            for (int x = 0; x < CutGuard::columns; ++x) {
                const float fx = static_cast<float>(x) / static_cast<float>(CutGuard::columns - 1);
                const float fy = static_cast<float>(y) / static_cast<float>(CutGuard::rows - 1);
                sig[static_cast<std::size_t>(y * CutGuard::columns + x)] = {
                    std::clamp(fx + shift, 0.0f, 1.0f),
                    std::clamp(fy, 0.0f, 1.0f),
                    std::clamp(0.5f * (1.0f - fx + fy), 0.0f, 1.0f)
                };
            }
        }
        return sig;
    }

    void TestCutGuard()
    {
        CutGuard::Signature flat{};
        for (auto& tile : flat) { tile = { 0.5f, 0.5f, 0.5f }; }
        const auto flatScore = CutGuard::Compare(flat, flat);
        Require(!flatScore.tested && !flatScore.cut, "near-uniform scenes skip cut testing");

        const auto sceneA = MakeGradient(0.0f);
        const auto sameScore = CutGuard::Compare(sceneA, sceneA);
        Require(sameScore.tested && !sameScore.cut, "identical textured scene is not a cut");

        CutGuard::Signature sceneB{};
        for (int y = 0; y < CutGuard::rows; ++y) {
            for (int x = 0; x < CutGuard::columns; ++x) {
                const float checker = ((x + y) & 1) ? 0.9f : 0.1f;
                sceneB[static_cast<std::size_t>(y * CutGuard::columns + x)] = {
                    checker, 1.0f - checker, 0.25f
                };
            }
        }
        const auto cutScore = CutGuard::Compare(sceneA, sceneB);
        Require(cutScore.tested && cutScore.cut, "disjoint high-contrast scenes trigger cut guard");
    }

    void TestDisplayWindow()
    {
        DisplayWindow win;
        win.Submitted(10, DisplayWindow::Generated);
        win.Submitted(11, DisplayWindow::Real);
        win.Sample(10, 100, 100, 1000, 100000);
        win.Sample(11, 101, 101, 2000, 100000);
        Require(win.held[DisplayWindow::Generated].count == 1, "consecutive sample records generated frame");
        Require(win.held[DisplayWindow::Generated].refreshes[1] == 1, "1-refresh hold lands in bucket 1");
        Require(win.held[DisplayWindow::Generated].timed == 1 && win.held[DisplayWindow::Generated].ms > 9.9,
            "matching sync refresh records elapsed ms");

        // Regression: out-of-order refresh or presentId must never underflow unsigned counters.
        win.Submitted(12, DisplayWindow::Real);
        win.Sample(12, 99, 99, 1500, 100000); // presentRefresh < last_.presentRefresh
        Require(win.held[DisplayWindow::Real].count == 1 && win.held[DisplayWindow::Real].refreshes[0] == 1,
            "decreasing refresh clamps to bucket 0 without underflow");
        Require(win.held[DisplayWindow::Real].timed == 0, "decreasing QPC ticks do not record negative ms");

        const unsigned unsampledBefore = win.unsampled;
        const unsigned disjointBefore = win.disjoint;
        win.Sample(5, 105, 105, 3000, 100000); // presentId < last_.presentId
        Require(win.unsampled == unsampledBefore && win.disjoint == disjointBefore + 1,
            "decreasing presentId triggers disjoint instead of underflowing unsampled");

        // Regression: startup syncTicks == 0 must not produce a bogus multi-hour duration.
        DisplayWindow startup;
        startup.Submitted(1, DisplayWindow::Real);
        startup.Submitted(2, DisplayWindow::Real);
        startup.Sample(1, 10, 10, 0, 100000);
        startup.Sample(2, 11, 11, 2846492500000LL, 100000);
        Require(startup.held[DisplayWindow::Real].count == 1 && startup.held[DisplayWindow::Real].timed == 0 &&
            startup.held[DisplayWindow::Real].maxMs == 0.0,
            "zero startup syncTicks does not compute bogus elapsed duration");
    }

    void TestSelectPhasesAndMultiplier()
    {
        Require(!ValidMultiplier(1) && ValidMultiplier(2) && ValidMultiplier(6) && !ValidMultiplier(7),
            "ValidMultiplier admits x2 through x6 only");

        const std::array<std::uint32_t, 3> okWords{ 0, 0, 0 };
        const auto ok = SelectPhases(3, false, false, okWords);
        Require(ok.phases == 3 && !ok.reset && !ok.bypass && !ok.imageCut, "clean words admit all phases");

        const std::array<std::uint32_t, 3> bypassWords{ 0, 1, 0 };
        const auto bypassed = SelectPhases(3, false, false, bypassWords);
        Require(bypassed.phases == 0 && bypassed.bypass, "any non-zero low byte triggers bypass");

        const auto cut = SelectPhases(3, false, true, okWords);
        Require(cut.phases == 0 && cut.imageCut, "imageCut suppresses phases");

        const auto reset = SelectPhases(3, true, false, okWords);
        Require(reset.phases == 0 && reset.reset, "reset suppresses phases");
    }

    void TestResearchParameters()
    {
        ResearchParameters params;
        params.Set("Count", 4u);
        int asInt = 0;
        double asDouble = 0.0;
        Require(NVSDK_NGX_SUCCEED(params.Get("Count", &asInt)) && asInt == 4,
            "ResearchParameters converts numeric types on Get");
        Require(NVSDK_NGX_SUCCEED(params.Get("Count", &asDouble)) && asDouble == 4.0,
            "ResearchParameters converts unsigned to double");

        int dummy = 42;
        params.Set("Ptr", static_cast<void*>(&dummy));
        void* outPtr = nullptr;
        Require(NVSDK_NGX_SUCCEED(params.Get("Ptr", &outPtr)) && outPtr == &dummy,
            "ResearchParameters round-trips pointers");
        Require(NVSDK_NGX_FAILED(params.Get("Ptr", &asInt)),
            "ResearchParameters rejects reading a pointer as a number");
        params.Reset();
        Require(params.Count() == 0, "Reset empties ResearchParameters");
    }

    void TestWarpPrimitivesAndSignature()
    {
        using Microsoft::WRL::ComPtr;
        ComPtr<IDXGIFactory4> factory;
        ComPtr<IDXGIAdapter> warp;
        ComPtr<ID3D12Device> device;
        if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) ||
            FAILED(factory->EnumWarpAdapter(IID_PPV_ARGS(&warp))) ||
            FAILED(D3D12CreateDevice(warp.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&device)))) {
            std::puts("SKIP WARP D3D12 checks (WARP unavailable)");
            return;
        }

        D3D12_COMMAND_QUEUE_DESC qDesc{};
        qDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        ComPtr<ID3D12CommandQueue> queue;
        Require(SUCCEEDED(device->CreateCommandQueue(&qDesc, IID_PPV_ARGS(&queue))), "WARP queue created");

        FenceTimeline timeline;
        Require(SUCCEEDED(timeline.Create(device.Get())), "FenceTimeline created");
        CommandListPool pool;
        pool.device = device;

        // Verify Discard() cleanly closes and frees an unsubmitted list.
        ID3D12GraphicsCommandList* list{};
        Require(SUCCEEDED(pool.Begin(timeline, &list)) && list != nullptr, "CommandListPool Begin succeeded");
        pool.Discard();
        Require(!pool.open.has_value(), "CommandListPool Discard clears open list");
        Require(SUCCEEDED(pool.Begin(timeline, &list)) && list != nullptr, "CommandListPool Begin after Discard reuses slot");
        Require(pool.entries.size() == 1, "Discard reused existing allocator instead of leaking");

        // Verify SceneSignaturePass initializes and executes cleanly on WARP.
        SceneSignaturePass sigPass;
        Require(sigPass.Initialize(device.Get()), "SceneSignaturePass initialized on WARP");

        D3D12_RESOURCE_DESC texDesc{};
        texDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        texDesc.Width = 256;
        texDesc.Height = 144;
        texDesc.DepthOrArraySize = 1;
        texDesc.MipLevels = 1;
        texDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        texDesc.SampleDesc.Count = 1;
        ComPtr<ID3D12Resource> hudless, readback;
        Require(SUCCEEDED(CreateTexture2D(device.Get(), texDesc, hudless)), "WARP hudless texture created");
        Require(SUCCEEDED(CreateBuffer(device.Get(), SceneSignaturePass::kSignatureBytes,
            D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST, readback)), "WARP readback buffer created");

        sigPass.Record(list, hudless.Get(), DXGI_FORMAT_R8G8B8A8_UNORM, false, readback.Get(), 0);
        Require(SUCCEEDED(pool.Submit(queue.Get(), timeline)), "CommandListPool Submit succeeded");
        Require(SUCCEEDED(timeline.WaitAll()), "FenceTimeline WaitAll retired signature pass on WARP");
    }

    struct FakeFlipDriver
    {
        static inline int nextStatus = 0;
        static inline UINT nextFeedback = 0;
        static inline NvFlipConfigV2 lastConfig{};
        static inline unsigned callCount = 0;

        static void Reset()
        {
            nextStatus = 0;
            nextFeedback = 0;
            lastConfig = {};
            callCount = 0;
        }

        static int __cdecl SetFlipConfig(IUnknown*, UINT, NvFlipConfigV2* cfg)
        {
            ++callCount;
            if (!cfg) { return -1; }
            lastConfig = *cfg;
            cfg->flipConfigFeedbackMask = nextFeedback;
            return nextStatus;
        }
    };

    void TestFlipMetering()
    {
        auto* dummyQueue = reinterpret_cast<ID3D12CommandQueue*>(static_cast<uintptr_t>(0x1000));

        // 1. Probe refusal keeps metering disabled and never configures driver state.
        FakeFlipDriver::Reset();
        FakeFlipDriver::nextStatus = -7;
        {
            FlipMeteringController ctrl(&FakeFlipDriver::SetFlipConfig);
            Require(!ctrl.Probe(dummyQueue), "failed off-only probe rejects flip metering");
            const auto snap = ctrl.Snapshot();
            Require(snap.probed && !snap.admitted && snap.refused && !snap.configured && !snap.unsafe,
                "refused probe marks refused without configured/unsafe");
            Require(!ctrl.CanAutoMeter(), "refused probe disables Auto VSync metering");
            Require(!ctrl.ConfigureBatch(dummyQueue, 4, 16.0), "ConfigureBatch skips after probe refusal");
            Require(FakeFlipDriver::callCount == 1, "no driver calls after probe refusal");
        }

        // 2. Admission, batch config, 1/8 growth damper, speedup, NoIndependentFlip, and clean Disable.
        FakeFlipDriver::Reset();
        {
            FlipMeteringController ctrl(&FakeFlipDriver::SetFlipConfig);
            Require(ctrl.Probe(dummyQueue), "status 0 probe admits flip metering");
            Require(FakeFlipDriver::lastConfig.version == kFlipConfigVersion2 &&
                FakeFlipDriver::lastConfig.nFramesPerBatch == 0 &&
                FakeFlipDriver::lastConfig.nPresentedFramesPerBatch == 1,
                "probe sends exact off-only NV_FLIP_CONFIG_V2");
            Require(ctrl.CanAutoMeter(), "admitted probe enables Auto VSync metering");

            Require(ctrl.ConfigureBatch(dummyQueue, 4, 16.0), "4x batch configures metering");
            Require(FakeFlipDriver::lastConfig.nFramesPerBatch == 4 &&
                FakeFlipDriver::lastConfig.nPresentedFramesPerBatch == 4 &&
                FakeFlipDriver::lastConfig.timePerBatchMs > 15.99f &&
                FakeFlipDriver::lastConfig.timePerBatchMs < 16.01f,
                "batch passes count and timePerBatchMs");

            // Upward jump from 16 ms -> 40 ms with same output count is capped at +1/8 = 18 ms.
            Require(ctrl.ConfigureBatch(dummyQueue, 4, 40.0), "growth-limited batch stays metered");
            Require(FakeFlipDriver::lastConfig.timePerBatchMs > 17.99f &&
                FakeFlipDriver::lastConfig.timePerBatchMs < 18.01f,
                "growth damper caps upward batch time to +1/8");
            Require(ctrl.Snapshot().growthLimited == 1, "growthLimited counter increments");

            // Speedup applies immediately without damping.
            Require(ctrl.ConfigureBatch(dummyQueue, 4, 12.0), "speedup applies immediately");
            Require(FakeFlipDriver::lastConfig.timePerBatchMs > 11.99f &&
                FakeFlipDriver::lastConfig.timePerBatchMs < 12.01f,
                "shorter batch time is not damped");

            // NoIndependentFlip feedback clears metered while keeping configured.
            FakeFlipDriver::nextFeedback = kNoIndependentFlipMask;
            Require(!ctrl.ConfigureBatch(dummyQueue, 4, 12.0), "NoIndependentFlip clears metered");
            Require(ctrl.Snapshot().configured && !ctrl.Snapshot().metered,
                "NoIndependentFlip retains configured=true, metered=false");

            // Clean disable clears configured and resets outputs/batchMs.
            FakeFlipDriver::nextFeedback = 0;
            Require(ctrl.Disable(dummyQueue), "Disable clears active driver flip config");
            Require(FakeFlipDriver::lastConfig.nFramesPerBatch == 0 &&
                FakeFlipDriver::lastConfig.nPresentedFramesPerBatch == 1,
                "Disable sends off-only NV_FLIP_CONFIG_V2");
            Require(!ctrl.Snapshot().configured && !ctrl.Snapshot().metered && !ctrl.Snapshot().unsafe,
                "clean Disable clears configured/metered without unsafe");
        }

        // 3. Consecutive failures reach refusal; failed Disable while configured latches unsafe.
        FakeFlipDriver::Reset();
        {
            FlipMeteringController ctrl(&FakeFlipDriver::SetFlipConfig);
            Require(ctrl.Probe(dummyQueue), "probe succeeds");
            FakeFlipDriver::nextStatus = -1;
            for (std::uint32_t i = 0; i < kFlipFailureLimit; ++i) {
                Require(!ctrl.ConfigureBatch(dummyQueue, 2, 16.0), "failing enable returns false");
            }
            Require(ctrl.Snapshot().refused && ctrl.Snapshot().configured,
                "failure limit latches refused while preserving configured");
            Require(!ctrl.CanEnable() && !ctrl.CanAutoMeter(),
                "refused state blocks CanEnable and CanAutoMeter so caller disables config");
            Require(!ctrl.Disable(dummyQueue), "failing Disable while configured returns false");
            Require(ctrl.IsUnsafe() && ctrl.Snapshot().unsafe && !ctrl.CanAutoMeter(),
                "failed Disable latches unsafe and blocks auto-metering");

            // Even if a subsequent Disable returns 0, unsafe stays latched for the session.
            FakeFlipDriver::nextStatus = 0;
            Require(ctrl.Disable(dummyQueue), "later Disable clears configured");
            Require(ctrl.IsUnsafe() && !ctrl.CanEnable() && !ctrl.Configured(),
                "unsafe remains latched after later Disable succeeds");
        }

        // 4. PlanMeteredStep early-release math and one-spacing cap.
        {
            using Clock = std::chrono::steady_clock;
            const auto anchor = Clock::now();
            MeteredStepPlan plan{};
            // Spacing 4.0 ms, lead 2.5 ms -> clamped to spacing / 2 = 2.0 ms.
            Require(PlanMeteredStep(anchor, 4.0, 1, 2.5, anchor, plan), "PlanMeteredStep succeeds");
            Require(plan.leadMs > 1.99 && plan.leadMs < 2.01 && !plan.capped,
                "lead clamps to half spacing (2.0 ms) for 4.0 ms spacing");
            const double deltaMs = std::chrono::duration<double, std::milli>(plan.deadline - anchor).count();
            Require(deltaMs > 1.95 && deltaMs < 2.05, "index 1 releases at anchor + 2.0 ms");

            // Index 3 from now=anchor would be anchor + 10.0 ms, which caps to now + 4.0 ms.
            Require(PlanMeteredStep(anchor, 4.0, 3, 2.5, anchor, plan), "PlanMeteredStep caps far deadline");
            Require(plan.capped, "deadline beyond now + spacing is capped");
            const double cappedMs = std::chrono::duration<double, std::milli>(plan.deadline - anchor).count();
            Require(cappedMs > 3.95 && cappedMs < 4.05, "capped deadline equals now + spacing");
        }
    }

    // Builds a minimal, structurally valid x64 PE32+ DLL image containing only an
    // export directory with the given ASCII export names (no executable code).
    std::vector<std::uint8_t> BuildSyntheticPE64Dll(const std::vector<std::string>& exportNames)
    {
        constexpr std::uint32_t kSectionRva = 0x1000;
        constexpr std::uint32_t kSectionFileOffset = 0x200;

        std::vector<std::uint8_t> section;
        const std::uint32_t dirOffset = 0;
        const std::uint32_t nameTableOffset = static_cast<std::uint32_t>(sizeof(IMAGE_EXPORT_DIRECTORY));
        const std::uint32_t stringsStart = nameTableOffset +
            static_cast<std::uint32_t>(exportNames.size() * sizeof(std::uint32_t));

        std::vector<std::uint32_t> nameRvas;
        std::vector<std::uint8_t> strings;
        for (const auto& name : exportNames) {
            nameRvas.push_back(kSectionRva + stringsStart + static_cast<std::uint32_t>(strings.size()));
            strings.insert(strings.end(), name.begin(), name.end());
            strings.push_back(0);
        }

        IMAGE_EXPORT_DIRECTORY exp{};
        exp.NumberOfNames = static_cast<DWORD>(exportNames.size());
        exp.AddressOfNames = kSectionRva + nameTableOffset;

        section.resize(stringsStart + strings.size(), 0);
        std::memcpy(section.data() + dirOffset, &exp, sizeof(exp));
        if (!nameRvas.empty()) {
            std::memcpy(section.data() + nameTableOffset, nameRvas.data(),
                nameRvas.size() * sizeof(std::uint32_t));
        }
        if (!strings.empty()) {
            std::memcpy(section.data() + stringsStart, strings.data(), strings.size());
        }

        const std::uint32_t rawSize = static_cast<std::uint32_t>(((section.size() + 0x1FFu) / 0x200u) * 0x200u);
        section.resize(rawSize, 0);

        std::vector<std::uint8_t> image(kSectionFileOffset + rawSize, 0);
        IMAGE_DOS_HEADER dos{};
        dos.e_magic = IMAGE_DOS_SIGNATURE;
        dos.e_lfanew = 0x80;
        std::memcpy(image.data(), &dos, sizeof(dos));

        const std::size_t peOff = static_cast<std::size_t>(dos.e_lfanew);
        const DWORD peSig = IMAGE_NT_SIGNATURE;
        std::memcpy(image.data() + peOff, &peSig, sizeof(peSig));

        IMAGE_FILE_HEADER coff{};
        coff.Machine = IMAGE_FILE_MACHINE_AMD64;
        coff.NumberOfSections = 1;
        coff.SizeOfOptionalHeader = sizeof(IMAGE_OPTIONAL_HEADER64);
        coff.Characteristics = IMAGE_FILE_EXECUTABLE_IMAGE | IMAGE_FILE_DLL;
        std::memcpy(image.data() + peOff + sizeof(peSig), &coff, sizeof(coff));

        IMAGE_OPTIONAL_HEADER64 opt{};
        opt.Magic = IMAGE_NT_OPTIONAL_HDR64_MAGIC;
        opt.NumberOfRvaAndSizes = IMAGE_NUMBEROF_DIRECTORY_ENTRIES;
        opt.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT].VirtualAddress = kSectionRva;
        opt.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT].Size = static_cast<DWORD>(section.size());
        const std::size_t optOff = peOff + sizeof(peSig) + sizeof(coff);
        std::memcpy(image.data() + optOff, &opt, sizeof(opt));

        IMAGE_SECTION_HEADER sec{};
        std::memcpy(sec.Name, ".edata", 6);
        sec.Misc.VirtualSize = static_cast<DWORD>(section.size());
        sec.VirtualAddress = kSectionRva;
        sec.SizeOfRawData = rawSize;
        sec.PointerToRawData = kSectionFileOffset;
        std::memcpy(image.data() + optOff + sizeof(opt), &sec, sizeof(sec));

        std::memcpy(image.data() + kSectionFileOffset, section.data(), section.size());
        return image;
    }

    void TestRuntimeProbe()
    {
        const auto root = std::filesystem::temp_directory_path() / L"trp-anr-probe-tests";
        std::error_code ec;
        std::filesystem::remove_all(root, ec);
        struct Cleanup {
            std::filesystem::path dir;
            ~Cleanup() { std::error_code e; std::filesystem::remove_all(dir, e); }
        } cleanup{ root };

        const auto anrDir = root / L"TheosRenderPipeline" / L"ANR";
        const auto archiveDir = anrDir / L"Apex Neural Rendering FG" / L"dlssg";
        std::filesystem::create_directories(archiveDir, ec);

        // 1. Empty folder yields None with no rejection reason.
        {
            const auto none = ProbeRuntime({}, root);
            Require(!none.Available() && none.build == RuntimeBuild::None && none.rejectionReason.empty(),
                "missing ANR runtime reports None without rejection");
        }

        const auto writeBytes = [](const std::filesystem::path& p, const std::vector<std::uint8_t>& bytes) {
            std::ofstream out(p, std::ios::binary | std::ios::trunc);
            out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
        };

        // 2. Archive-layout drop-in with all 4 required NGX exports is admitted as Custom (future build) with HDR10.
        const auto validDll = BuildSyntheticPE64Dll({
            "NVSDK_NGX_D3D12_Init_Ext",
            "NVSDK_NGX_D3D12_CreateFeature",
            "NVSDK_NGX_D3D12_EvaluateFeature",
            "NVSDK_NGX_D3D12_ReleaseFeature",
        });
        writeBytes(archiveDir / L"nvngx_dlssg.dll", validDll);
        {
            const auto found = ProbeRuntime({}, root);
            Require(found.Available() && found.build == RuntimeBuild::Custom && found.SupportsHDR10(),
                "future ANR DLL in archive path is admitted as Custom with HDR10");
            Require(found.summary.starts_with("custom (") && found.sha256.size() == 64,
                "custom build records size and SHA-256 summary");
        }

        // 3. Direct drop-in in ANR\nvngx_dlssg.dll takes precedence over the archive path,
        //    and a DLL missing NVSDK_NGX_D3D12_Init_Ext (like official NVIDIA nvngx_dlssg.dll) is rejected.
        const auto missingInitDll = BuildSyntheticPE64Dll({
            "NVSDK_NGX_D3D12_CreateFeature",
            "NVSDK_NGX_D3D12_EvaluateFeature",
            "NVSDK_NGX_D3D12_ReleaseFeature",
            "NVSDK_NGX_GetGPUArchitecture",
        });
        writeBytes(anrDir / L"nvngx_dlssg.dll", missingInitDll);
        {
            const auto rejected = ProbeRuntime({}, root);
            Require(!rejected.Available() && !rejected.rejectionReason.empty(),
                "DLL missing NVSDK_NGX_D3D12_Init_Ext is rejected cleanly");
        }

        // 4. Relative RuntimePath resolves against the plugin directory.
        {
            const auto viaRel = ProbeRuntime(L"TheosRenderPipeline\\ANR\\Apex Neural Rendering FG\\dlssg\\nvngx_dlssg.dll", root);
            Require(viaRel.Available() && viaRel.build == RuntimeBuild::Custom,
                "relative RuntimePath resolves against plugin directory");
        }

        // 5. Non-PE file is rejected cleanly.
        writeBytes(anrDir / L"nvngx_dlssg.dll", { 'N', 'O', 'P', 'E', 0, 1, 2, 3 });
        {
            const auto bad = ProbeRuntime({}, root);
            Require(!bad.Available() && !bad.rejectionReason.empty(), "non-PE file is rejected cleanly");
        }
    }

    void TestOutputRateSampler()
    {
        Telemetry::OutputRateSampler sampler;
        // Simulate 40 base FPS with ANR x4 (4 outputs per batch, 25 ms per batch).
        std::uint64_t batches = 1;
        std::uint64_t outputs = 4;
        sampler.Update(0.0, { Telemetry::OutputSource::ANR, 1, batches, outputs, true });
        Require(!sampler.Rate().available, "baseline sample is not yet available");
        for (int i = 1; i <= 40; ++i) {
            ++batches;
            outputs += 4;
            sampler.Update(i * 25.0, { Telemetry::OutputSource::ANR, 1, batches, outputs, true });
        }
        Require(sampler.Rate().available && sampler.Rate().source == Telemetry::OutputSource::ANR,
            "ANR output rate becomes available after 1 second");
        Require(std::abs(sampler.Rate().fps - 160.0f) < 0.5f,
            "ANR x4 at 40 base FPS reports ~160 FPS runtime output");

        // Epoch bump (e.g. resize / re-attach) cleanly re-baselines without a spike.
        sampler.Update(1025.0, { Telemetry::OutputSource::ANR, 2, 1, 4, true });
        Require(!sampler.Rate().available, "ANR epoch bump re-baselines output rate");
    }

    void TestInputReusePolicy()
    {
        // Auto: GPU wait at x2-x3, companion, ANR off, or when NR is active; CPU drain at x4-x6 without NR.
        Require(ShouldUseGpuInputReuse(2, true, false, false, InputReuseOverride::Auto), "Auto x2 without NR uses GPU wait");
        Require(ShouldUseGpuInputReuse(3, true, false, false, InputReuseOverride::Auto), "Auto x3 without NR uses GPU wait");
        Require(!ShouldUseGpuInputReuse(4, true, false, false, InputReuseOverride::Auto), "Auto x4 without NR uses CPU drain");
        Require(!ShouldUseGpuInputReuse(6, true, false, false, InputReuseOverride::Auto), "Auto x6 without NR uses CPU drain");
        Require(ShouldUseGpuInputReuse(4, true, false, true, InputReuseOverride::Auto), "Auto x4 with NR active uses GPU wait");
        Require(ShouldUseGpuInputReuse(6, true, false, true, InputReuseOverride::Auto), "Auto x6 with NR active uses GPU wait");
        Require(ShouldUseGpuInputReuse(4, true, true, false, InputReuseOverride::Auto), "Auto x4 with companion GPU uses GPU wait");
        Require(ShouldUseGpuInputReuse(4, false, false, false, InputReuseOverride::Auto), "Auto with ANR off uses GPU wait");

        // Lab overrides always win regardless of multiplier or NR state.
        Require(ShouldUseGpuInputReuse(6, true, false, false, InputReuseOverride::GpuWait), "GpuWait override forces GPU wait at x6");
        Require(!ShouldUseGpuInputReuse(2, true, true, true, InputReuseOverride::CpuDrain), "CpuDrain override forces CPU drain at x2");
    }
}

int main()
{
    TestCutGuard();
    TestDisplayWindow();
    TestSelectPhasesAndMultiplier();
    TestResearchParameters();
    TestWarpPrimitivesAndSignature();
    TestFlipMetering();
    TestRuntimeProbe();
    TestOutputRateSampler();
    TestInputReusePolicy();
    std::puts("PASS ANR unit tests (CutGuard, DisplayWindow, SelectPhases, ResearchParameters, WARP D3D12 primitives, FlipMetering, RuntimeProbe, OutputRateSampler, InputReusePolicy)");
    return 0;
}
