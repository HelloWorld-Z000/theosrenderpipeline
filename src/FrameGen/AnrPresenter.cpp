#include "AnrPresenter.h"

#include "AnrCutGuard.h"
#include "AnrD3D12Primitives.h"
#include "AnrSceneSignature.h"
#include "D3D12Helpers.h"
#include "ResearchNgxParameters.h"

#include <Windows.h>
#include <nvsdk_ngx.h>
#include <sl_consts.h>
#include <wrl/client.h>

#include <array>
#include <cstring>
#include <utility>

namespace TheosRenderPipeline::ANR
{
    namespace
    {
        using Microsoft::WRL::ComPtr;
        using InitFn = NVSDK_NGX_Result(NVSDK_CONV*)(unsigned long long, const wchar_t*, ID3D12Device*, NVSDK_NGX_Version, const void*);
        using PopulateFn = NVSDK_NGX_Result(NVSDK_CONV*)(NVSDK_NGX_Parameter*);
        using CreateFn = NVSDK_NGX_Result(NVSDK_CONV*)(ID3D12GraphicsCommandList*, NVSDK_NGX_Feature, NVSDK_NGX_Parameter*, NVSDK_NGX_Handle**);
        using EvaluateFn = decltype(&NVSDK_NGX_D3D12_EvaluateFeature);
        using ReleaseFn = NVSDK_NGX_Result(NVSDK_CONV*)(NVSDK_NGX_Handle*);

        constexpr UINT64 kSignatureOffset = MaxPhases * sizeof(std::uint32_t);
    }

    struct Presenter::State
    {
        ComPtr<ID3D12Device> device;
        HMODULE module{}; // Process resident, including a failed SDK initialization.
        PopulateFn populate{};
        CreateFn create{};
        EvaluateFn evaluate{};
        ReleaseFn release{};
        NVSDK_NGX_Handle* feature{};
        ResearchParameters params;
        sl::Constants camera{};
        SceneSignaturePass signature;
        ComPtr<ID3D12Resource> readback;
        ComPtr<ID3D12Resource> zero;
        ComPtr<ID3D12Resource> providerReal;
        std::array<ComPtr<ID3D12Resource>, MaxPhases> generated;
        std::array<ComPtr<ID3D12Resource>, MaxPhases> flags;
        CutGuard::Signature previous{};
        UINT width{};
        UINT height{};
        UINT renderWidth{};
        UINT renderHeight{};
        DXGI_FORMAT colorFormat{ DXGI_FORMAT_UNKNOWN };
        D3D12_RESOURCE_DESC outputDesc{};
        unsigned phases{};
        unsigned outputPhases{};
        unsigned maxPhases{ MaxPhases };
        bool available{};
        bool pending{};
        bool resetCurrent{};
        bool resetNext{ true };
        bool havePrevious{};
        const char* status{ "ANR has not opened" };

        void ClearFrameResources()
        {
            providerReal.Reset();
            generated = {};
            flags = {};
        }

        bool EnsurePhaseResources(unsigned count)
        {
            for (unsigned i = 0; i < count; ++i) {
                if (!generated[i] &&
                    FAILED(CreateCommittedResource(device.Get(), outputDesc, D3D12_HEAP_TYPE_DEFAULT,
                        D3D12_RESOURCE_STATE_COMMON, generated[i]))) {
                    return false;
                }
                if (!flags[i] &&
                    FAILED(CreateBuffer(device.Get(), 4, D3D12_HEAP_TYPE_DEFAULT,
                        D3D12_RESOURCE_STATE_UNORDERED_ACCESS, flags[i], true))) {
                    return false;
                }
            }
            return true;
        }

        // Returns true if NGX feature creation succeeded; sets createInvoked if
        // NGX's create entry point was entered (so GPU retirement is required).
        bool AllocateFrame(ID3D12GraphicsCommandList* list, D3D12_RESOURCE_DESC color,
            D3D12_RESOURCE_DESC guide, bool& createInvoked)
        {
            createInvoked = false;
            width = static_cast<UINT>(color.Width);
            height = color.Height;
            colorFormat = color.Format;
            renderWidth = static_cast<UINT>(guide.Width);
            renderHeight = guide.Height;
            color.Alignment = 0;
            color.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
            outputDesc = color;
            if (FAILED(CreateCommittedResource(device.Get(), color, D3D12_HEAP_TYPE_DEFAULT,
                    D3D12_RESOURCE_STATE_UNORDERED_ACCESS, providerReal)) ||
                !EnsurePhaseResources(phases)) {
                ClearFrameResources();
                return false;
            }
            params.Reset();
            if (populate) { populate(&params); }
            unsigned maximum{};
            params.Get("DLSSG.MultiFrameCountMax", &maximum);
            maxPhases = maximum ? (std::min)(maximum, MaxPhases) : MaxPhases;
            if (maximum && maximum < phases) {
                ClearFrameResources();
                return false;
            }
            WriteSize();
            params.Set(NVSDK_NGX_Parameter_CreationNodeMask, 1u);
            params.Set(NVSDK_NGX_Parameter_VisibilityNodeMask, 1u);
            params.Set("DLSSG.DynamicResolution", 0u);
            createInvoked = true;
            return NVSDK_NGX_SUCCEED(create(list, NVSDK_NGX_Feature_FrameGeneration, &params, &feature)) && feature;
        }

        void WriteSize()
        {
            params.Set(NVSDK_NGX_Parameter_Width, width);
            params.Set(NVSDK_NGX_Parameter_Height, height);
            params.Set("DLSSG.Width", width);
            params.Set("DLSSG.Height", height);
            params.Set("DLSSG.BackbufferFormat", static_cast<unsigned>(colorFormat));
            params.Set("DLSSG.InternalWidth", renderWidth);
            params.Set("DLSSG.InternalHeight", renderHeight);
        }

        void SetCamera(bool hdr10)
        {
            params.Set("DLSSG.DepthInverted", unsigned(camera.depthInverted == sl::eTrue));
            params.Set("DLSSG.CameraMotionIncluded", unsigned(camera.cameraMotionIncluded == sl::eTrue));
            params.Set("DLSSG.MvecJittered", unsigned(camera.motionVectorsJittered == sl::eTrue));
            params.Set("DLSSG.ColorBuffersHDR", unsigned(hdr10));
            params.Set("DLSSG.MvecScaleX", camera.mvecScale.x * static_cast<float>(renderWidth));
            params.Set("DLSSG.MvecScaleY", camera.mvecScale.y * static_cast<float>(renderHeight));
            params.Set("DLSSG.JitterOffsetX", camera.jitterOffset.x);
            params.Set("DLSSG.JitterOffsetY", camera.jitterOffset.y);
            params.Set("DLSSG.CameraNear", camera.cameraNear);
            params.Set("DLSSG.CameraFar", camera.cameraFar);
            params.Set("DLSSG.CameraFOV", camera.cameraFOV);
            params.Set("DLSSG.CameraAspectRatio", camera.cameraAspectRatio);
            params.Set("DLSSG.CameraPosX", camera.cameraPos.x);
            params.Set("DLSSG.CameraPosY", camera.cameraPos.y);
            params.Set("DLSSG.CameraPosZ", camera.cameraPos.z);
            params.Set("DLSSG.CameraFwdX", camera.cameraFwd.x);
            params.Set("DLSSG.CameraFwdY", camera.cameraFwd.y);
            params.Set("DLSSG.CameraFwdZ", camera.cameraFwd.z);
            params.Set("DLSSG.CameraUpX", camera.cameraUp.x);
            params.Set("DLSSG.CameraUpY", camera.cameraUp.y);
            params.Set("DLSSG.CameraUpZ", camera.cameraUp.z);
            params.Set("DLSSG.CameraRightX", camera.cameraRight.x);
            params.Set("DLSSG.CameraRightY", camera.cameraRight.y);
            params.Set("DLSSG.CameraRightZ", camera.cameraRight.z);
            params.Set("DLSSG.ClipToPrevClip", static_cast<void*>(&camera.clipToPrevClip));
            params.Set("DLSSG.PrevClipToClip", static_cast<void*>(&camera.prevClipToClip));
            params.Set("DLSSG.CameraViewToClip", static_cast<void*>(&camera.cameraViewToClip));
            params.Set("DLSSG.ClipToCameraView", static_cast<void*>(&camera.clipToCameraView));
        }

        bool Fail(const char* reason)
        {
            available = false;
            outputPhases = 0;
            status = reason;
            return false;
        }
    };

    Presenter::Presenter() : state_(std::make_unique<State>()) {}

    Presenter::~Presenter()
    {
        // The host owns the failure-retention rule. A caller that cannot prove
        // retirement must keep the SDK's parameter memory and resources alive.
        if (state_ && (state_->pending || state_->feature)) {
            (void)state_.release();
        }
    }

    bool Presenter::Open(ID3D12Device* device, const std::filesystem::path& dll, unsigned multiplier)
    {
        auto& s = *state_;
        if (!device || !dll.is_absolute() || s.module || !ValidMultiplier(multiplier)) {
            return s.Fail("invalid ANR startup configuration");
        }
        s.device = device;
        s.phases = multiplier - 1;
        s.module = LoadLibraryExW(dll.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
        if (!s.module) { return s.Fail("ANR DLL could not be loaded"); }
        const auto get = [&](const char* name) { return GetProcAddress(s.module, name); };
        const auto init = reinterpret_cast<InitFn>(get("NVSDK_NGX_D3D12_Init_Ext"));
        s.populate = reinterpret_cast<PopulateFn>(get("NVSDK_NGX_D3D12_PopulateParameters_Impl"));
        s.create = reinterpret_cast<CreateFn>(get("NVSDK_NGX_D3D12_CreateFeature"));
        s.evaluate = reinterpret_cast<EvaluateFn>(get("NVSDK_NGX_D3D12_EvaluateFeature"));
        s.release = reinterpret_cast<ReleaseFn>(get("NVSDK_NGX_D3D12_ReleaseFeature"));
        if (!init || !s.create || !s.evaluate || !s.release) {
            return s.Fail("ANR NGX entry points are incomplete");
        }
        wchar_t temp[MAX_PATH]{};
        const DWORD copied = GetTempPathW(MAX_PATH, temp);
        if (!copied || copied >= MAX_PATH ||
            NVSDK_NGX_FAILED(init(1, temp, device, NVSDK_NGX_Version_API, nullptr))) {
            return s.Fail("ANR could not initialize the D3D12 device");
        }
        if (!s.signature.Initialize(device) ||
            FAILED(CreateBuffer(device, kSignatureOffset + SceneSignaturePass::kSignatureBytes,
                D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST, s.readback)) ||
            FAILED(CreateBuffer(device, 4, D3D12_HEAP_TYPE_UPLOAD,
                D3D12_RESOURCE_STATE_GENERIC_READ, s.zero))) {
            return s.Fail("ANR could not allocate the cut and bypass readbacks");
        }
        void* value{};
        const D3D12_RANGE noRead{};
        if (FAILED(s.zero->Map(0, &noRead, &value))) {
            return s.Fail("ANR bypass initialization failed");
        }
        std::memset(value, 0, 4);
        const D3D12_RANGE written{ 0, 4 };
        s.zero->Unmap(0, &written);
        s.available = true;
        s.status = "ANR ready";
        return true;
    }

    bool Presenter::Record(ID3D12GraphicsCommandList* list, const Inputs& inputs,
        const sl::Constants& camera, unsigned frameId)
    {
        auto& s = *state_;
        s.outputPhases = 0;
        if (!s.available || s.pending || !list) { return false; }
        if (!inputs.real || !inputs.hudless || !inputs.ui || !inputs.depth || !inputs.motion) {
            Skip();
            return false;
        }
        const auto color = inputs.real->GetDesc();
        const auto guide = inputs.motion->GetDesc();
        const auto format = inputs.hdr10 ? DXGI_FORMAT_R10G10B10A2_UNORM : DXGI_FORMAT_R8G8B8A8_UNORM;
        const auto ui = inputs.ui->GetDesc();
        const bool uiValid = MatchesTexture2D(ui, format, color.Width, color.Height) ||
            (inputs.hdr10 && MatchesTexture2D(ui, DXGI_FORMAT_R16G16B16A16_UNORM, color.Width, color.Height));
        if (color.Width < 128 || color.Width > 8192 || color.Height < 72 || color.Height > 4320 ||
            !MatchesTexture2D(color, format, color.Width, color.Height) ||
            !MatchesTexture2D(inputs.hudless->GetDesc(), format, color.Width, color.Height) ||
            !uiValid ||
            !MatchesTexture2D(inputs.depth->GetDesc(), DXGI_FORMAT_R32_FLOAT, guide.Width, guide.Height) ||
            !MatchesTexture2D(guide, DXGI_FORMAT_R16G16_FLOAT, guide.Width, guide.Height)) {
            Skip();
            return false;
        }
        if (s.feature && (color.Width != s.width || color.Height != s.height || color.Format != s.colorFormat ||
            guide.Width != s.renderWidth || guide.Height != s.renderHeight)) {
            // The previous evaluation was resolved only after retirement.
            if (!ReleaseAfterRetirement()) { return false; }
        }
        if (!s.feature) {
            bool createInvoked{};
            if (!s.AllocateFrame(list, color, guide, createInvoked)) {
                s.Fail("ANR NGX feature creation failed");
                s.pending = createInvoked;
                return createInvoked;
            }
        }

        s.resetCurrent = std::exchange(s.resetNext, false) || camera.reset == sl::eTrue;
        s.camera = camera;
        s.signature.Record(list, inputs.hudless, s.colorFormat, inputs.hdr10, s.readback.Get(), kSignatureOffset);

        const std::array guides{ inputs.hudless, inputs.ui, inputs.depth, inputs.motion };
        {
            D3D12Helpers::BarrierBatch barriers(list);
            barriers.Add(inputs.real, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            // ANR B19/B20 expects guide inputs in COPY_DEST state.
            for (auto* texture : guides) {
                barriers.Add(texture, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
            }
            for (unsigned i = 0; i < s.phases; ++i) {
                barriers.Add(s.generated[i].Get(), D3D12_RESOURCE_STATE_COMMON,
                    D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            }
            barriers.Flush();
        }

        s.WriteSize();
        s.SetCamera(inputs.hdr10);
        s.params.Set("DLSSG.Reset", unsigned(s.resetCurrent));
        s.params.Set("DLSSG.BackbufferFrameID", frameId);
        s.params.Set("DLSSG.MultiFrameCount", s.phases);
        s.params.Set("DLSSG.Backbuffer", inputs.real);
        s.params.Set("DLSSG.HUDLess", inputs.hudless);
        s.params.Set("DLSSG.UI", inputs.ui);
        s.params.Set("DLSSG.Depth", inputs.depth);
        s.params.Set("DLSSG.MVecs", inputs.motion);
        s.params.Set("DLSSG.OutputReal", static_cast<ID3D12Resource*>(s.providerReal.Get()));

        bool evaluated = true;
        for (unsigned i = 0; i < s.phases; ++i) {
            auto* flag = s.flags[i].Get();
            D3D12Helpers::Transition(list, flag, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST);
            list->CopyBufferRegion(flag, 0, s.zero.Get(), 0, 4);
            D3D12Helpers::Transition(list, flag, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            s.params.Set("DLSSG.MultiFrameIndex", i + 1);
            s.params.Set("DLSSG.OutputInterpolated", static_cast<ID3D12Resource*>(s.generated[i].Get()));
            s.params.Set("DLSSG.OutputDisableInterpolation", static_cast<ID3D12Resource*>(flag));
            if (NVSDK_NGX_FAILED(s.evaluate(list, s.feature, &s.params, nullptr))) {
                evaluated = false;
                break;
            }
        }

        {
            D3D12Helpers::BarrierBatch barriers(list);
            for (unsigned i = 0; i < s.phases; ++i) {
                barriers.Add(s.flags[i].Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                    D3D12_RESOURCE_STATE_COPY_SOURCE);
            }
            barriers.Flush();
        }
        for (unsigned i = 0; i < s.phases; ++i) {
            list->CopyBufferRegion(s.readback.Get(), i * 4u, s.flags[i].Get(), 0, 4);
        }
        {
            D3D12Helpers::BarrierBatch barriers(list);
            for (unsigned i = 0; i < s.phases; ++i) {
                barriers.Add(s.flags[i].Get(), D3D12_RESOURCE_STATE_COPY_SOURCE,
                    D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                barriers.Add(s.generated[i].Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                    D3D12_RESOURCE_STATE_COMMON);
            }
            barriers.Add(inputs.real, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
            for (auto* texture : guides) {
                barriers.Add(texture, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
            }
            barriers.Flush();
        }

        s.pending = true;
        if (!evaluated) { s.Fail("ANR NGX evaluation failed"); }
        return true;
    }

    Decision Presenter::ResolveAfterRetirement()
    {
        auto& s = *state_;
        if (!std::exchange(s.pending, false)) { return {}; }
        if (!s.available) { return {}; }
        const D3D12_RANGE read{ 0, kSignatureOffset + SceneSignaturePass::kSignatureBytes };
        void* mapped{};
        if (FAILED(s.readback->Map(0, &read, &mapped))) {
            s.Fail("ANR bypass mapping failed");
            return {};
        }
        std::array<std::uint32_t, MaxPhases> flags{};
        CutGuard::Signature current{};
        std::memcpy(flags.data(), mapped, s.phases * sizeof(flags[0]));
        std::memcpy(current.data(), static_cast<const unsigned char*>(mapped) + kSignatureOffset, sizeof(current));
        const D3D12_RANGE noWrite{};
        s.readback->Unmap(0, &noWrite);
        const bool imageCut = s.havePrevious && !s.resetCurrent && CutGuard::Compare(s.previous, current).cut;
        s.previous = current;
        s.havePrevious = true;
        const auto decision = SelectPhases(s.phases, s.resetCurrent, imageCut, { flags.data(), s.phases });
        if (decision.imageCut && !decision.bypass) { s.resetNext = true; }
        s.outputPhases = decision.phases;
        return decision;
    }

    void Presenter::Skip()
    {
        state_->outputPhases = 0;
        state_->resetNext = true;
        state_->havePrevious = false;
    }

    bool Presenter::Pending() const { return state_->pending; }
    bool Presenter::Ready() const { return state_->available; }
    const char* Presenter::Status() const { return state_->status; }
    unsigned Presenter::PhaseCount() const { return state_->outputPhases; }
    ID3D12Resource* Presenter::Phase(unsigned index) const
    {
        return index < PhaseCount() ? state_->generated[index].Get() : nullptr;
    }

    bool Presenter::ReleaseAfterRetirement()
    {
        auto& s = *state_;
        if (s.feature && NVSDK_NGX_FAILED(s.release(s.feature))) {
            return s.Fail("ANR feature release failed");
        }
        s.feature = nullptr;
        s.pending = false;
        s.ClearFrameResources();
        Skip();
        return true;
    }

    bool Presenter::SetMultiplierAfterRetirement(unsigned multiplier)
    {
        if (!ValidMultiplier(multiplier) || !Ready() || Pending()) { return false; }
        const unsigned nextPhases = multiplier - 1;
        if (state_->phases == nextPhases) { return true; }
        // CreateFeature does not take MultiFrameCount; keep the live ANR feature
        // and grow output/flag slots in place to avoid a ~1.3 s rebuild stall.
        if (state_->feature && nextPhases <= state_->maxPhases && state_->EnsurePhaseResources(nextPhases)) {
            // Release surplus phase textures and bypass buffers when lowering multiplier (GPU is idle).
            for (unsigned i = nextPhases; i < MaxPhases; ++i) {
                state_->generated[i].Reset();
                state_->flags[i].Reset();
            }
            state_->phases = nextPhases;
            Skip();
            return true;
        }
        if (!ReleaseAfterRetirement()) { return false; }
        state_->phases = nextPhases;
        return true;
    }
}
