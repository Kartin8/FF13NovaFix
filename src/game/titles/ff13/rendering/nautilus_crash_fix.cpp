#include "game/titles/ff13/rendering/nautilus_crash_fix.h"

#include "patch/iat_hook.h"
#include "diagnostics/log.h"

#include <windows.h>
#include <d3d9.h>

#include <atomic>
#include <cstdint>

namespace novafix::game::ff13_nautilus_crash_fix {
namespace {

using D3DXCreateTextureFn = HRESULT (WINAPI*)(
    IDirect3DDevice9* device, UINT width, UINT height, UINT mipLevels,
    DWORD usage, D3DFORMAT format, D3DPOOL pool,
    IDirect3DTexture9** texture);

bool IsNautilusMovieTexture(
    UINT width, UINT height, UINT mipLevels, DWORD usage,
    D3DFORMAT format, D3DPOOL pool) {
    return width == 1280u && height == 720u && mipLevels == 1u &&
           usage == 0u && format == D3DFMT_DXT1 && pool == D3DPOOL_MANAGED;
}

INIT_ONCE g_installOnce = INIT_ONCE_STATIC_INIT;
D3DXCreateTextureFn g_createTexture{};
std::atomic_bool g_allocationFailureActive{};

bool IsAllocationFailure(HRESULT result) {
    return result == D3DERR_OUTOFVIDEOMEMORY || result == E_OUTOFMEMORY;
}

HRESULT CreateDirect(
    IDirect3DDevice9* device, UINT width, UINT height, UINT mipLevels,
    DWORD usage, D3DFORMAT format, D3DPOOL pool,
    IDirect3DTexture9** texture) {
    if (!device || !texture) return D3DERR_INVALIDCALL;
    *texture = nullptr;
    return device->CreateTexture(
        width, height, mipLevels, usage, format, pool, texture, nullptr);
}

HRESULT WINAPI D3DXCreateTextureHook(
    IDirect3DDevice9* device, UINT width, UINT height, UINT mipLevels,
    DWORD usage, D3DFORMAT format, D3DPOOL pool,
    IDirect3DTexture9** texture) {
    if (!g_createTexture) return D3DERR_INVALIDCALL;

    const bool nautilusMovieTexture = IsNautilusMovieTexture(
        width, height, mipLevels, usage, format, pool);
    if (nautilusMovieTexture && texture) *texture = nullptr;
    const HRESULT nativeResult = g_createTexture(
        device, width, height, mipLevels, usage, format, pool, texture);
    if (SUCCEEDED(nativeResult) || !texture || *texture ||
        !nautilusMovieTexture) {
        if (nautilusMovieTexture && SUCCEEDED(nativeResult)) {
            g_allocationFailureActive.store(false, std::memory_order_release);
        }
        return nativeResult;
    }

    // Free GPU copies of managed resources before giving up. Their system-memory
    // copies remain available for Direct3D to upload again
    if (device && IsAllocationFailure(nativeResult)) {
        (void)device->EvictManagedResources();
        IDirect3DTexture9* retried{};
        const HRESULT retryResult = g_createTexture(
            device, width, height, mipLevels, usage, format, pool, &retried);
        if (SUCCEEDED(retryResult) && retried) {
            g_allocationFailureActive.store(
                false, std::memory_order_release);
            *texture = retried;
            return retryResult;
        }
        if (retried) retried->Release();
    }

    IDirect3DTexture9* directManaged{};
    const HRESULT directManagedResult = CreateDirect(
        device, width, height, mipLevels, usage, format, pool,
        &directManaged);
    if (SUCCEEDED(directManagedResult) && directManaged) {
        g_allocationFailureActive.store(false, std::memory_order_release);
        *texture = directManaged;
        return directManagedResult;
    }
    if (directManaged) directManaged->Release();

    // If DXT1 creation fails, let D3DX decode to ARGB at 1280x720 so movie UVs stay unchanged
    // Keep the texture MANAGED because this hook does not handle its Reset lifetime
    IDirect3DTexture9* argbManaged{};
    const HRESULT argbManagedResult = CreateDirect(
        device, width, height, mipLevels, usage, D3DFMT_A8R8G8B8, pool,
        &argbManaged);
    if (SUCCEEDED(argbManagedResult) && argbManaged) {
        g_allocationFailureActive.store(false, std::memory_order_release);
        *texture = argbManaged;
        return argbManagedResult;
    }
    if (argbManaged) argbManaged->Release();

    if (!g_allocationFailureActive.exchange(true, std::memory_order_acq_rel)) {
        LogWarning("XIII Nautilus movie texture allocation failed: hr=0x%08lX",
                   static_cast<unsigned long>(nativeResult));
    }
    return nativeResult;
}

BOOL CALLBACK InstallOnce(PINIT_ONCE, PVOID, PVOID*) {
    (void)PatchExecutableImport(
        "d3dx9_43.dll", "D3DXCreateTexture",
        reinterpret_cast<void*>(&D3DXCreateTextureHook),
        reinterpret_cast<void**>(&g_createTexture));
    return TRUE;
}

} // namespace

void Install() {
    InitOnceExecuteOnce(&g_installOnce, &InstallOnce, nullptr, nullptr);
}

} // namespace novafix::game::ff13_nautilus_crash_fix
