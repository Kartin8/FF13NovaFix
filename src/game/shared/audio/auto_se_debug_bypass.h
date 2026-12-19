#pragma once

#include "game/core/image_view.h"
#include "patch/detour32.h"

#include <windows.h>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>

namespace novafix::game::auto_se_debug {

struct Contract {
    const char* write4Name;
    const char* write6Name;
    uint32_t write4Rva;
    uint32_t write6Rva;
    std::span<const BYTE> write4Prefix;
    std::span<const BYTE> write6Prefix;
};

struct InstalledHooks {
    patch::Detour32 write4;
    patch::Detour32 write6;
};

inline BOOL __fastcall Write4Hook(void*, void*, int, int, int, int) {
    return TRUE;
}

inline BOOL __fastcall Write6Hook(void*, void*, int, int, int, int,
                                  void*, size_t) {
    return TRUE;
}

inline unsigned Install(const ImageView& image, const Contract& contract,
                        InstalledHooks& hooks) {
    const uintptr_t base = reinterpret_cast<uintptr_t>(image.Bytes().data());
    unsigned count = 0u;
    if (contract.write4Rva != 0u && !contract.write4Prefix.empty() &&
        image.At(contract.write4Rva, contract.write4Prefix.size())) {
        BYTE* const target = reinterpret_cast<BYTE*>(base + contract.write4Rva);
        if (memcmp(target, contract.write4Prefix.data(),
                   contract.write4Prefix.size()) == 0 &&
            hooks.write4.Install(
                contract.write4Name, target,
                reinterpret_cast<void*>(&Write4Hook),
                std::as_bytes(contract.write4Prefix))) {
            ++count;
        }
    }
    if (contract.write6Rva != 0u && !contract.write6Prefix.empty() &&
        image.At(contract.write6Rva, contract.write6Prefix.size())) {
        BYTE* const target = reinterpret_cast<BYTE*>(base + contract.write6Rva);
        if (memcmp(target, contract.write6Prefix.data(),
                   contract.write6Prefix.size()) == 0 &&
            hooks.write6.Install(
                contract.write6Name, target,
                reinterpret_cast<void*>(&Write6Hook),
                std::as_bytes(contract.write6Prefix))) {
            ++count;
        }
    }
    return count;
}

} // namespace novafix::game::auto_se_debug
