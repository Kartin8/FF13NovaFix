#include "game/titles/lightning_returns/snapshot/image_capture.h"

#include "diagnostics/log.h"
#include "overlay/overlay.h"

#include <windows.h>
#include <wincodec.h>

#include <limits.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <wchar.h>

namespace novafix::game::lr_snapshot::capture {
namespace {

constexpr size_t kMaxSnapshotPath = 1024u;

template <typename T>
void ReleaseCom(T*& object) {
    if (!object) return;
    object->Release();
    object = nullptr;
}

bool EnsureSnapshotDirectory(wchar_t (&outDir)[kMaxSnapshotPath]) {
    const DWORD len = GetModuleFileNameW(nullptr, outDir, kMaxSnapshotPath);
    if (len == 0u || len >= kMaxSnapshotPath) return false;

    size_t slash = len;
    while (slash > 0u && outDir[slash - 1u] != L'\\' &&
           outDir[slash - 1u] != L'/') {
        --slash;
    }
    if (slash == 0u || slash + 10u >= kMaxSnapshotPath) return false;
    memcpy(outDir + slash, L"snapshots", 10u * sizeof(wchar_t));

    if (!CreateDirectoryW(outDir, nullptr) &&
        GetLastError() != ERROR_ALREADY_EXISTS) {
        return false;
    }
    const DWORD attrs = GetFileAttributesW(outDir);
    return attrs != INVALID_FILE_ATTRIBUTES &&
           (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0u;
}

bool MakeSnapshotPath(wchar_t (&outFullPath)[kMaxSnapshotPath],
                      char (&outFileName)[128]) {
    wchar_t dirPath[kMaxSnapshotPath];
    if (!EnsureSnapshotDirectory(dirPath)) return false;

    SYSTEMTIME st = {};
    GetLocalTime(&st);

    for (unsigned suffix = 0u; suffix < 1000u; ++suffix) {
        if (suffix == 0u) {
            _snprintf_s(
                outFileName, sizeof(outFileName), _TRUNCATE,
                "LR_Snapshot_%04u-%02u-%02u_%02u-%02u-%02u-%03u.png",
                st.wYear, st.wMonth, st.wDay,
                st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
        } else {
            _snprintf_s(
                outFileName, sizeof(outFileName), _TRUNCATE,
                "LR_Snapshot_%04u-%02u-%02u_%02u-%02u-%02u-%03u_%u.png",
                st.wYear, st.wMonth, st.wDay,
                st.wHour, st.wMinute, st.wSecond, st.wMilliseconds, suffix);
        }

        if (_snwprintf_s(
                outFullPath, kMaxSnapshotPath, _TRUNCATE,
                L"%ls\\%hs", dirPath, outFileName) < 0) {
            return false;
        }
        if (GetFileAttributesW(outFullPath) == INVALID_FILE_ATTRIBUTES) {
            return true;
        }
    }
    return false;
}

bool EncodePng(const wchar_t* path, const CapturedImage& image) {
    if (!path || !image.pixels || !image.width || !image.height ||
        image.sizeBytes == 0u || image.sizeBytes > UINT_MAX) {
        return false;
    }

    const HRESULT apartment = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool uninitialize = SUCCEEDED(apartment);
    if (FAILED(apartment) && apartment != RPC_E_CHANGED_MODE) return false;

    IWICImagingFactory* factory = nullptr;
    IWICStream* stream = nullptr;
    IWICBitmapEncoder* encoder = nullptr;
    IWICBitmapFrameEncode* frame = nullptr;
    IPropertyBag2* options = nullptr;

    HRESULT result = CoCreateInstance(
        CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
        IID_PPV_ARGS(&factory));
    if (SUCCEEDED(result)) result = factory->CreateStream(&stream);
    if (SUCCEEDED(result)) {
        result = stream->InitializeFromFilename(path, GENERIC_WRITE);
    }
    if (SUCCEEDED(result)) {
        result = factory->CreateEncoder(
            GUID_ContainerFormatPng, nullptr, &encoder);
    }
    if (SUCCEEDED(result)) {
        result = encoder->Initialize(stream, WICBitmapEncoderNoCache);
    }
    if (SUCCEEDED(result)) {
        result = encoder->CreateNewFrame(&frame, &options);
    }
    if (SUCCEEDED(result)) result = frame->Initialize(options);
    if (SUCCEEDED(result)) result = frame->SetSize(image.width, image.height);
    WICPixelFormatGUID format = GUID_WICPixelFormat32bppBGRA;
    if (SUCCEEDED(result)) result = frame->SetPixelFormat(&format);
    if (SUCCEEDED(result) &&
        !IsEqualGUID(format, GUID_WICPixelFormat32bppBGRA)) {
        result = E_FAIL;
    }
    if (SUCCEEDED(result)) {
        result = frame->WritePixels(
            image.height, image.width * 4u,
            static_cast<UINT>(image.sizeBytes), image.pixels);
    }
    if (SUCCEEDED(result)) result = frame->Commit();
    if (SUCCEEDED(result)) result = encoder->Commit();
    const bool saved = SUCCEEDED(result);

    ReleaseCom(options);
    ReleaseCom(frame);
    ReleaseCom(encoder);
    ReleaseCom(stream);
    ReleaseCom(factory);
    if (uninitialize) CoUninitialize();
    return saved;
}

void ExecuteSaveJob(const CapturedImage& image) {
    wchar_t fullPath[kMaxSnapshotPath] = {};
    char fileName[128] = {};
    const bool hasPath = MakeSnapshotPath(fullPath, fileName);
    const bool saved = hasPath && EncodePng(fullPath, image);
    if (!saved) {
        if (hasPath && fullPath[0] != L'\0') {
            DeleteFileW(fullPath);
        }
        LogError("LR Snapshot PNG encode failed");
        overlay::ShowNotification(
            "Snapshot could not be saved\nSee NovaFix.log for details.");
        return;
    }

    Log("LR Snapshot saved: %ls", fullPath);
    char notice[192];
    _snprintf_s(notice, sizeof(notice), _TRUNCATE,
                "Snapshot saved\nsnapshots\\%s", fileName);
    overlay::ShowNotification(notice);
}

DWORD WINAPI AsyncSaveWorker(LPVOID param) {
    auto* const job = static_cast<CapturedImage*>(param);
    if (job) {
        ExecuteSaveJob(*job);
        FreeImage(*job);
        HeapFree(GetProcessHeap(), 0u, job);
    }
    return 0;
}

} // namespace

void FreeImage(CapturedImage& image) {
    if (image.pixels) {
        HeapFree(GetProcessHeap(), 0u, image.pixels);
    }
    image = {};
}

bool CaptureBackBufferPixels(IDirect3DDevice9* device, CapturedImage& out) {
    out = {};
    if (!device) return false;

    IDirect3DSurface9* backBuffer = nullptr;
    IDirect3DSurface9* resolved = nullptr;
    IDirect3DSurface9* systemMemory = nullptr;

    HRESULT result = device->GetBackBuffer(
        0u, 0u, D3DBACKBUFFER_TYPE_MONO, &backBuffer);
    D3DSURFACE_DESC desc = {};
    if (SUCCEEDED(result) && backBuffer) {
        result = backBuffer->GetDesc(&desc);
    }
    if (SUCCEEDED(result) && (!desc.Width || !desc.Height)) {
        result = D3DERR_INVALIDCALL;
    }
    if (SUCCEEDED(result) &&
        desc.Format != D3DFMT_A8R8G8B8 &&
        desc.Format != D3DFMT_X8R8G8B8) {
        LogError("LR Snapshot rejected back-buffer format %u",
                 static_cast<unsigned>(desc.Format));
        result = D3DERR_INVALIDCALL;
    }

    const size_t rowBytes = static_cast<size_t>(desc.Width) * 4u;
    if (SUCCEEDED(result) &&
        (rowBytes == 0u || desc.Height > UINT_MAX / rowBytes)) {
        result = E_OUTOFMEMORY;
    }

    IDirect3DSurface9* gpuSource = backBuffer;
    if (SUCCEEDED(result) && desc.MultiSampleType != D3DMULTISAMPLE_NONE) {
        result = device->CreateRenderTarget(
            desc.Width, desc.Height, desc.Format,
            D3DMULTISAMPLE_NONE, 0u, FALSE, &resolved, nullptr);
        if (SUCCEEDED(result)) {
            result = device->StretchRect(
                backBuffer, nullptr, resolved, nullptr, D3DTEXF_NONE);
            gpuSource = resolved;
        }
    }
    if (SUCCEEDED(result)) {
        result = device->CreateOffscreenPlainSurface(
            desc.Width, desc.Height, desc.Format,
            D3DPOOL_SYSTEMMEM, &systemMemory, nullptr);
    }
    if (SUCCEEDED(result)) {
        result = device->GetRenderTargetData(gpuSource, systemMemory);
    }

    D3DLOCKED_RECT locked = {};
    bool isLocked = false;
    bool captured = false;
    if (SUCCEEDED(result)) {
        result = systemMemory->LockRect(&locked, nullptr, D3DLOCK_READONLY);
        isLocked = SUCCEEDED(result);
    }
    if (SUCCEEDED(result)) {
        const size_t totalBytes = rowBytes * static_cast<size_t>(desc.Height);
        auto* const buffer = static_cast<BYTE*>(
            HeapAlloc(GetProcessHeap(), 0u, totalBytes));
        if (!buffer) {
            result = E_OUTOFMEMORY;
        } else {
            for (UINT y = 0u; y < desc.Height; ++y) {
                const BYTE* const srcRow =
                    static_cast<const BYTE*>(locked.pBits) +
                    static_cast<ptrdiff_t>(y) * locked.Pitch;
                BYTE* const dstRow =
                    buffer + static_cast<size_t>(y) * rowBytes;
                memcpy(dstRow, srcRow, rowBytes);
                for (size_t x = 3u; x < rowBytes; x += 4u) {
                    dstRow[x] = 0xFFu;
                }
            }
            out = {desc.Width, desc.Height, buffer, totalBytes};
            captured = true;
        }
    }
    if (isLocked) systemMemory->UnlockRect();
    ReleaseCom(systemMemory);
    ReleaseCom(resolved);
    ReleaseCom(backBuffer);

    if (!captured) {
        FreeImage(out);
        LogError("LR Snapshot back-buffer capture failed: 0x%08lX",
                 static_cast<unsigned long>(result));
    }
    return captured;
}

void SaveAsync(CapturedImage& image) {
    if (!image.pixels || !image.width || !image.height ||
        image.sizeBytes == 0u) {
        FreeImage(image);
        return;
    }

    auto* const job = static_cast<CapturedImage*>(
        HeapAlloc(GetProcessHeap(), 0u, sizeof(CapturedImage)));
    if (!job) {
        ExecuteSaveJob(image);
        FreeImage(image);
        return;
    }

    *job = image;
    image = {};
    if (QueueUserWorkItem(
            &AsyncSaveWorker, job, WT_EXECUTELONGFUNCTION)) {
        return;
    }

    ExecuteSaveJob(*job);
    FreeImage(*job);
    HeapFree(GetProcessHeap(), 0u, job);
}

} // namespace novafix::game::lr_snapshot::capture
