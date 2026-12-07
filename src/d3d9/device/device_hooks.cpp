#include "d3d9/device/device_hooks.h"

#include "compat/compatibility.h"
#include "d3d9/backend.h"
#include "d3d9/device/device_registry.h"
#include "d3d9/device/device_shader_hooks.h"
#include "d3d9/device/device_state_hooks.h"
#include "d3d9/device/mip_lod_bias_controller.h"
#include "d3d9/device/redundant_state_filter.h"
#include "d3d9/presentation/presentation_router.h"
#include "d3d9/presentation/presentation_setup.h"
#include "d3d9/presentation/swap_chain_proxy.h"
#include "diagnostics/hook_profiler.h"
#include "diagnostics/log.h"
#include "display/aspect_ratio.h"
#include "display/display_profile.h"
#include "display/scissor_transform.h"
#include "game/core/game_profile.h"
#include "game/shared/timing/cutscene_terminal_frame.h"
#include "game/titles/ff13/camera/aspect_ratio.h"
#include "game/titles/ff13/rendering/gpu_sync_opt.h"
#include "game/titles/ff13/rendering/shadows/hw_pcf.h"
#include "game/titles/ff13/ui/menu/menu_aspect.h"
#include "game/titles/ff13/ui/prompts/prompt_mode_manager.h"
#include "game/titles/ff13/ui/scissor_fix.h"
#include "overlay/overlay.h"
#include "patch/vtable_cache.h"
#include "settings/graphics_settings.h"
#include "settings/performance_settings.h"

#include <windows.h>
#include <d3d9.h>

#include <array>
#include <cmath>
#include <cstdint>

namespace novafix::d3d9 {
namespace {

using namespace device_registry;

constexpr UINT kNativeUiVertexBufferSize = 358400u;

using ScreenQuad = std::array<float, 20>;

constexpr ScreenQuad kNativeScreenQuad{
    -1.0f - 1.0f / 1280.0f,  1.0f + 1.0f / 720.0f, 0.0f, 0.0f, 0.0f,
     1.0f - 1.0f / 1280.0f,  1.0f + 1.0f / 720.0f, 0.0f, 1.0f, 0.0f,
     1.0f - 1.0f / 1280.0f, -1.0f + 1.0f / 720.0f, 0.0f, 1.0f, 1.0f,
    -1.0f - 1.0f / 1280.0f, -1.0f + 1.0f / 720.0f, 0.0f, 0.0f, 1.0f,
};

bool IsNativeScreenQuad(const float* vertices, UINT stride) {
    if (!vertices || stride != 5u * sizeof(float)) return false;
    for (std::size_t i = 0; i < kNativeScreenQuad.size(); ++i) {
        if (!std::isfinite(vertices[i]) ||
            std::fabs(vertices[i] - kNativeScreenQuad[i]) > 0.00001f) {
            return false;
        }
    }
    return true;
}

ScreenQuad BuildCorrectedScreenQuad(UINT viewportWidth, UINT viewportHeight) {
    ScreenQuad corrected = kNativeScreenQuad;
    const float horizontal = 1.0f / static_cast<float>(viewportWidth);
    const float vertical = 1.0f / static_cast<float>(viewportHeight);
    for (std::size_t vertex = 0; vertex < 4; ++vertex) {
        const std::size_t base = vertex * 5u;
        corrected[base] = (vertex == 0 || vertex == 3 ? -1.0f : 1.0f) - horizontal;
        corrected[base + 1] = (vertex < 2 ? 1.0f : -1.0f) + vertical;
    }
    return corrected;
}

void PrepareForDeviceReset(IDirect3DDevice9* device) {
    game::cutscene_terminal_frame::BeforeDeviceReset();
    if (game::CurrentProfile().title == game::Title::FinalFantasyXIII) {
        game::ff13_gpu_sync_opt::BeforeDeviceReset(device);
        game::ff13_prompt_mode::BeforeDeviceReset();
        game::ff13_hw_shadow_pcf::OnBeforeReset(device);
    }
    overlay::BeforeDeviceReset(device);
    mip_lod_bias::ResetSamplerCache();
    redundant_state_filter::Invalidate(device);
    presentation::ResetPath();
}

HRESULT STDMETHODCALLTYPE DevicePresentHook(
    IDirect3DDevice9* self, const RECT* source, const RECT* destination,
    HWND overrideWindow, const RGNDATA* dirty) {
    static const auto totalPoint = hook_profiler::RegisterDynamicPoint(
        "hook.d3d9.device-present-total");
    static const auto originalPoint = hook_profiler::RegisterDynamicPoint(
        "hook.d3d9.device-present-original");
    const auto& functions = FindDeviceVtable(self);
    if (!functions.present) return D3DERR_INVALIDCALL;
    const DeviceRecord record = FindDevice(self);
    return presentation::RunPresent(
        self, record.window, presentation::Path::Device,
        totalPoint, originalPoint, [&] {
            return functions.present(
                self, source, destination, overrideWindow, dirty);
        });
}

HRESULT STDMETHODCALLTYPE DevicePresentExHook(
    IDirect3DDevice9Ex* self, const RECT* source, const RECT* destination,
    HWND overrideWindow, const RGNDATA* dirty, DWORD flags) {
    static const auto totalPoint = hook_profiler::RegisterDynamicPoint(
        "hook.d3d9.device-present-ex-total");
    static const auto originalPoint = hook_profiler::RegisterDynamicPoint(
        "hook.d3d9.device-present-ex-original");
    const auto& functions = FindDeviceVtable(self);
    if (!functions.presentEx) return D3DERR_INVALIDCALL;
    const DeviceRecord record = FindDevice(self);
    return presentation::RunPresent(
        self, record.window, presentation::Path::Device,
        totalPoint, originalPoint, [&] {
            return functions.presentEx(
                self, source, destination, overrideWindow, dirty, flags);
        });
}

ULONG STDMETHODCALLTYPE DeviceReleaseHook(IDirect3DDevice9* self) {
    const auto& functions = FindDeviceVtable(self);
    if (!functions.release) return 0;
    ULONG references = functions.release(self);
    if (references == 1 && overlay::OwnsDevice(self)) {
        // ImGui owns the sole remaining reference. Its shutdown performs the
        // final (nested) Release and the nested hook retires this device.
        overlay::DetachDevice(self);
        return 0;
    }
    if (references == 0) {
        overlay::DetachDevice(self);
        redundant_state_filter::Invalidate(self);
        presentation::ResetPath();
        DeactivateDevice(self);
    }
    return references;
}

HRESULT STDMETHODCALLTYPE SetScissorRectHook(
    IDirect3DDevice9* self, const RECT* rectangle) {
    NOVAFIX_PROFILE_SAMPLED_NAMED_SCOPE(
        hookTiming, "hook.d3d9.set-scissor-rect-total", 64u);
    const auto& functions = FindDeviceVtable(self);
    if (!functions.setScissorRect) return D3DERR_INVALIDCALL;
    if (!rectangle || !game::scissor_fix::ShouldTransformCurrentThread()) {
        return functions.setScissorRect(self, rectangle);
    }
    const bool xiiiAspect = game::ff13_aspect_ratio::IsActive();
    if (xiiiAspect && !game::ff13_aspect_ratio::IsDrawingGui()) {
        return functions.setScissorRect(self, rectangle);
    }

    const DeviceRecord record = FindDevice(self);
    UINT targetWidth = record.backBufferWidth;
    UINT targetHeight = record.backBufferHeight;
    if (game::CurrentProfile().title == game::Title::FinalFantasyXIII) {
        // GUI passes can use a viewport smaller than the presentation buffer.
        D3DVIEWPORT9 viewport{};
        if (SUCCEEDED(self->GetViewport(&viewport)) &&
            viewport.X == 0u && viewport.Y == 0u &&
            viewport.Width >= 640u && viewport.Height >= 480u) {
            targetWidth = viewport.Width;
            targetHeight = viewport.Height;
        }
    }
    if (targetWidth < 640u || targetHeight < 480u) {
        return functions.setScissorRect(self, rectangle);
    }

    const display::ScissorRect source{
        rectangle->left, rectangle->top, rectangle->right, rectangle->bottom};
    display::ScissorRect menuListRect{};
    if (xiiiAspect && targetWidth == record.backBufferWidth &&
        targetHeight == record.backBufferHeight &&
        game::ff13_ui::menu_aspect::ActiveGuiListScissorRect(
            source, menuListRect)) {
        const RECT output{
            menuListRect.left, menuListRect.top,
            menuListRect.right, menuListRect.bottom};
        return functions.setScissorRect(self, &output);
    }

    const display::ScissorRect scaled = xiiiAspect
        ? display::FitAuthoredScissorRectToViewport(
              source, display::ResolveAspectRatio(targetWidth, targetHeight))
        : display::ScaleScissorRect(source, targetWidth, targetHeight);
    const RECT output{scaled.left, scaled.top, scaled.right, scaled.bottom};
    return functions.setScissorRect(self, &output);
}

HRESULT STDMETHODCALLTYPE CreateVertexBufferHook(
    IDirect3DDevice9* self, UINT length, DWORD usage, DWORD fvf, D3DPOOL pool,
    IDirect3DVertexBuffer9** output, HANDLE* shared) {
    NOVAFIX_PROFILE_NAMED_SCOPE(
        hookTiming, "hook.d3d9.create-vertex-buffer-total");
    const auto& functions = FindDeviceVtable(self);
    if (!functions.createVertexBuffer) return D3DERR_INVALIDCALL;

    const bool isNativeUiVb =
        length == kNativeUiVertexBufferSize && usage == 0u && fvf == 0u &&
        pool == D3DPOOL_MANAGED && shared == nullptr;
    if (isNativeUiVb &&
        compat::compatibility::AllowsNovaFixChanges() &&
        game::Supports(game::Capability::UiVertexBufferOptimization) &&
        settings::Active().optimizeUiVertexBuffer) {
        const HRESULT result = functions.createVertexBuffer(
            self, length, D3DUSAGE_DYNAMIC | D3DUSAGE_WRITEONLY, fvf,
            D3DPOOL_SYSTEMMEM, output, shared);
        if (SUCCEEDED(result)) return result;
    }
    return functions.createVertexBuffer(
        self, length, usage, fvf, pool, output, shared);
}

HRESULT STDMETHODCALLTYPE DrawPrimitiveUPHook(
    IDirect3DDevice9* self, D3DPRIMITIVETYPE primitiveType, UINT primitiveCount,
    const void* vertexData, UINT stride) {
    NOVAFIX_PROFILE_SAMPLED_NAMED_SCOPE(
        hookTiming, "hook.d3d9.draw-primitive-up-total", 64u);
    const auto& functions = FindDeviceVtable(self);
    if (!functions.drawPrimitiveUP) return D3DERR_INVALIDCALL;
    if (primitiveType != D3DPT_TRIANGLEFAN || primitiveCount != 2u ||
        !settings::CorrectScreenSpaceAlignmentEnabled() ||
        !IsNativeScreenQuad(static_cast<const float*>(vertexData), stride)) {
        return functions.drawPrimitiveUP(
            self, primitiveType, primitiveCount, vertexData, stride);
    }

    D3DVIEWPORT9 viewport{};
    if (SUCCEEDED(self->GetViewport(&viewport)) &&
        viewport.Width >= 1u && viewport.Height >= 1u) {
        const ScreenQuad corrected =
            BuildCorrectedScreenQuad(viewport.Width, viewport.Height);
        return functions.drawPrimitiveUP(
            self, primitiveType, primitiveCount, corrected.data(), stride);
    }
    return functions.drawPrimitiveUP(
        self, primitiveType, primitiveCount, vertexData, stride);
}

HRESULT STDMETHODCALLTYPE DeviceResetHook(
    IDirect3DDevice9* self, D3DPRESENT_PARAMETERS* parameters) {
    const auto& functions = FindDeviceVtable(self);
    if (!functions.reset) return D3DERR_INVALIDCALL;

    const DeviceRecord record = FindDevice(self);
    const bool conservativeRecovery =
        game::CurrentProfile().title == game::Title::FinalFantasyXIII;
    const HRESULT cooperativeResult = conservativeRecovery
        ? self->TestCooperativeLevel() : D3D_OK;
    if (!(conservativeRecovery && cooperativeResult != D3D_OK)) {
        if (record.forcedProfile && compat::compatibility::AllowsNovaFixChanges()) {
            display::ApplyProfile(record.window, parameters);
        }
        presentation_setup::ApplyDevicePolicy(self, parameters);
    } else {
        // GRC::OnSwap_ already supplies profiled swap-chain parameters.
        // Do not rebuild them through IDirect3D9 during XIII device recovery.
        Log("XIII recovery Reset preserving swap-chain parameters: cooperative=0x%08lX",
            static_cast<unsigned long>(cooperativeResult));
    }
    PrepareForDeviceReset(self);
    const HRESULT result = functions.reset(self, parameters);
    overlay::AfterDeviceReset(self, result);
    if (SUCCEEDED(result)) UpdateDevicePresentation(self, parameters);
    Log("IDirect3DDevice9::Reset device=%p result=0x%08lX size=%ux%u", self,
        static_cast<unsigned long>(result),
        parameters ? parameters->BackBufferWidth : 0,
        parameters ? parameters->BackBufferHeight : 0);
    return result;
}

HRESULT STDMETHODCALLTYPE DeviceResetExHook(
    IDirect3DDevice9Ex* self, D3DPRESENT_PARAMETERS* parameters,
    D3DDISPLAYMODEEX* fullscreenMode) {
    const auto& functions = FindDeviceVtable(self);
    if (!functions.resetEx) return D3DERR_INVALIDCALL;

    const DeviceRecord record = FindDevice(self);
    if (record.forcedProfile &&
        compat::compatibility::AllowsNovaFixChanges()) {
        display::ApplyProfile(record.window, parameters);
    }
    presentation_setup::ApplyDevicePolicy(self, parameters);

    IDirect3D9* d3d = nullptr;
    IDirect3D9Ex* d3dEx = nullptr;
    if (SUCCEEDED(self->GetDirect3D(&d3d)) && d3d) {
        d3d->QueryInterface(
            IID_IDirect3D9Ex, reinterpret_cast<void**>(&d3dEx));
        d3d->Release();
    }
    D3DDEVICE_CREATION_PARAMETERS creation{};
    self->GetCreationParameters(&creation);
    D3DDISPLAYMODEEX adjustedMode{};
    D3DDISPLAYMODEEX* effectiveMode =
        presentation_setup::ResolveFullscreenMode(
            d3dEx, creation.AdapterOrdinal, parameters, fullscreenMode,
            adjustedMode);

    PrepareForDeviceReset(self);
    const HRESULT result =
        functions.resetEx(self, parameters, effectiveMode);
    overlay::AfterDeviceReset(self, result);
    if (SUCCEEDED(result)) {
        UpdateDevicePresentation(self, parameters);
        if (fullscreenMode && effectiveMode) {
            *fullscreenMode = *effectiveMode;
        }
    }
    if (d3dEx) d3dEx->Release();
    Log("IDirect3DDevice9Ex::ResetEx device=%p result=0x%08lX size=%ux%u",
        self, static_cast<unsigned long>(result),
        parameters ? parameters->BackBufferWidth : 0,
        parameters ? parameters->BackBufferHeight : 0);
    return result;
}

HRESULT STDMETHODCALLTYPE CreateAdditionalSwapChainHook(
    IDirect3DDevice9* self, D3DPRESENT_PARAMETERS* parameters,
    IDirect3DSwapChain9** output) {
    const auto& functions = FindDeviceVtable(self);
    if (!functions.createAdditionalSwapChain) return D3DERR_INVALIDCALL;
    const DeviceRecord record = FindDevice(self);
    return swap_chain::Wrap(
        functions.createAdditionalSwapChain(self, parameters, output),
        output, self, record.window, record.extended);
}

HRESULT STDMETHODCALLTYPE GetSwapChainHook(
    IDirect3DDevice9* self, UINT index, IDirect3DSwapChain9** output) {
    const auto& functions = FindDeviceVtable(self);
    if (!functions.getSwapChain) return D3DERR_INVALIDCALL;
    const DeviceRecord record = FindDevice(self);
    return swap_chain::Wrap(
        functions.getSwapChain(self, index, output),
        output, self, record.window, record.extended);
}

DeviceHookPolicy ConfigureDeviceHookPolicy() {
    const bool allowed = compat::compatibility::AllowsNovaFixChanges();
    const game::Title title = game::CurrentProfile().title;
    const bool isXiii2 = title == game::Title::FinalFantasyXIII2;
    const bool isXiiiOrXiii2 =
        title == game::Title::FinalFantasyXIII || isXiii2;
    const settings::GraphicsSettings graphics = settings::Active();
    const settings::PerformanceSettings performance =
        settings::ActivePerformance();

    const bool textureFiltering =
        allowed && game::Supports(game::Capability::TextureFiltering);
    const bool uiBuffers =
        allowed &&
        game::Supports(game::Capability::UiVertexBufferOptimization) &&
        graphics.optimizeUiVertexBuffer;
    const bool shaders =
        allowed && game::Supports(game::Capability::ShaderCorrection) &&
        graphics.xiii2ShaderCorrections;
    const bool redundantStates =
        allowed && isXiiiOrXiii2 && performance.xiii2OptimizeStateSubmission &&
        !backend::IsDxvk();
    const bool minimapVertex = allowed && isXiii2;

    DeviceHookPolicy policy{};
    policy.createVertexBuffer = uiBuffers;
    // Keep these hooks installed so their settings can change without touching
    // a live device vtable.
    policy.drawPrimitiveUp =
        allowed && game::Supports(game::Capability::ScreenSpaceAlignment);
    policy.setScissorRect =
        allowed && game::Supports(game::Capability::HighResolutionScissor);
    const bool ff13HwShadow =
        allowed &&
        game::CurrentProfile().title == game::Title::FinalFantasyXIII &&
        graphics.ff13HardwareShadowPcf;
    policy.setSamplerState = textureFiltering || redundantStates || ff13HwShadow;
    policy.createPixelShader = shaders || isXiii2 || ff13HwShadow;
    policy.createVertexShader = minimapVertex;
    policy.setPixelShader = isXiii2 || redundantStates || ff13HwShadow;
    policy.setPixelShaderConstantF = isXiii2 || redundantStates;
    policy.setRenderState = redundantStates;
    policy.setTexture = redundantStates || ff13HwShadow;
    policy.setVertexShaderConstantF = minimapVertex || redundantStates;
    policy.setVertexShaderConstantB = redundantStates;
    policy.setVertexShader = redundantStates || minimapVertex;
    policy.setVertexDeclaration = redundantStates;
    policy.setFvf = redundantStates;
    policy.setStreamSource = redundantStates;
    policy.setStreamSourceFreq = redundantStates;
    policy.setIndices = redundantStates;
    // Always hook StateBlock in XIII-2 so StateBlock::Apply resets minimap &
    // opaque-shadow flags (e.g. after ImGui's StateBlock) even when state filtering is Off.
    policy.stateBlocks = redundantStates || isXiii2 || ff13HwShadow;
    policy.redundantStateFilter = redundantStates;

    redundant_state_filter::Configure(policy.redundantStateFilter);
    mip_lod_bias::Configure(
        policy.setSamplerState, isXiii2,
        graphics.anisotropicFiltering, graphics.xiii2MipLodBias);
    return policy;
}

void InstallDeviceVtableHooks(
    IDirect3DDevice9* device, void** table, DeviceVtableRecord* record,
    const DeviceHookPolicy& policy, bool extended) {
    if (record->vtable) {
        bool reactivated = true;
        for (const patch::registry::ClaimId claim : record->claims) {
            if (claim && !patch::registry::ReactivateVtableClaim(claim)) {
                reactivated = false;
            }
        }
        if (!reactivated) {
            LogError("IDirect3DDevice9 hook reactivation failed: device=%p table=%p",
                     device, table);
        }
    }
    device_shader_hooks::Reactivate(table);
    device_state_hooks::Reactivate(table);

    device_state_hooks::Install(table, policy);
    device_shader_hooks::Install(table, policy);
    game::ff13_hw_shadow_pcf::InstallDeviceHooks(device);
    if (!record->vtable) {
        record->vtable = table;
        (void)patch::InstallVtableSlot(
            true, "d3d9-device:release", table, 2u,
            reinterpret_cast<void*>(&DeviceReleaseHook),
            record->release, Claim(*record, DeviceClaim::Release));
        (void)patch::InstallVtableSlot(
            true, "d3d9-device:create-additional-swap-chain", table, 13u,
            reinterpret_cast<void*>(&CreateAdditionalSwapChainHook),
            record->createAdditionalSwapChain,
            Claim(*record, DeviceClaim::CreateAdditionalSwapChain));
        (void)patch::InstallVtableSlot(
            true, "d3d9-device:get-swap-chain", table, 14u,
            reinterpret_cast<void*>(&GetSwapChainHook),
            record->getSwapChain, Claim(*record, DeviceClaim::GetSwapChain));
        (void)patch::InstallVtableSlot(
            true, "d3d9-device:reset", table, 16u,
            reinterpret_cast<void*>(&DeviceResetHook),
            record->reset, Claim(*record, DeviceClaim::Reset));
        (void)patch::InstallVtableSlot(
            true, "d3d9-device:present", table, 17u,
            reinterpret_cast<void*>(&DevicePresentHook),
            record->present, Claim(*record, DeviceClaim::Present));
        (void)patch::InstallVtableSlot(
            policy.setScissorRect, "d3d9-device:set-scissor-rect", table, 75u,
            reinterpret_cast<void*>(&SetScissorRectHook),
            record->setScissorRect,
            Claim(*record, DeviceClaim::SetScissorRect));
        (void)patch::InstallVtableSlot(
            policy.createVertexBuffer, "d3d9-device:create-vertex-buffer",
            table, 26u, reinterpret_cast<void*>(&CreateVertexBufferHook),
            record->createVertexBuffer,
            Claim(*record, DeviceClaim::CreateVertexBuffer));
        (void)patch::InstallVtableSlot(
            policy.drawPrimitiveUp, "d3d9-device:draw-primitive-up", table, 83u,
            reinterpret_cast<void*>(&DrawPrimitiveUPHook),
            record->drawPrimitiveUP,
            Claim(*record, DeviceClaim::DrawPrimitiveUp));
    }

    if (extended) {
        if (!record->presentEx) {
            (void)ReplaceVtableSlot(
                "d3d9-device:present-ex", table, 121,
                reinterpret_cast<void*>(&DevicePresentExHook),
                reinterpret_cast<void**>(&record->presentEx),
                Claim(*record, DeviceClaim::PresentEx));
        }
        if (!record->resetEx) {
            (void)ReplaceVtableSlot(
                "d3d9-device:reset-ex", table, 132,
                reinterpret_cast<void*>(&DeviceResetExHook),
                reinterpret_cast<void**>(&record->resetEx),
                Claim(*record, DeviceClaim::ResetEx));
        }
    }
}

} // namespace

namespace device_hooks {

void Register(
    IDirect3DDevice9* device, HWND window, bool forcedProfile,
    const D3DPRESENT_PARAMETERS* parameters, bool extended) {
    if (!device) return;
    void** table = *reinterpret_cast<void***>(device);
    const DeviceHookPolicy hookPolicy = ConfigureDeviceHookPolicy();
    device_registry::RegisterDevice(
        device, table, window, forcedProfile, parameters, extended,
        hookPolicy, &InstallDeviceVtableHooks);
}

void PreviewTextureFiltering(unsigned anisotropy, float mipLodBias) {
    mip_lod_bias::Preview(anisotropy, mipLodBias);
}

} // namespace device_hooks

} // namespace novafix::d3d9
