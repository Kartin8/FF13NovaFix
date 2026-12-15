#pragma once

#include <windows.h>

namespace novafix::d3d9::backend {

enum class LocalDxvkStatus {
    Ready,
    Missing,
    WrongArch64,
    Invalid,
};

HMODULE Module();
FARPROC Export(const char* name);
FARPROC ExportOrdinal(WORD ordinal);
bool IsDxvk();
LocalDxvkStatus InspectLocalDxvk();

} // namespace novafix::d3d9::backend
