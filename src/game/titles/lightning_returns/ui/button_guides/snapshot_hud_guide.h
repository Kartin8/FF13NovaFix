#pragma once

#include <windows.h>

#include <stddef.h>
#include <stdint.h>

namespace novafix::game::lr_prompt_guides::snapshot_hud_guide {

inline constexpr size_t kMaximumSourceBytes = 256u;

using LayoutNodeFindFn = void* (__cdecl*)(void*, int);
using LayoutCreateFn = void* (__thiscall*)(void*, int);
using TextLabelRebuildFn = int (__thiscall*)(void*, const void*, int);

struct NativeApi {
    LayoutNodeFindFn layoutNodeFind;
    LayoutCreateFn layoutCreate;
    TextLabelRebuildFn textLabelRebuild;
};

struct CreatedGuide {
    void* label;
    void* vtable;
    void* alignmentContainer;
    void* alignmentReferenceLabel;
    float alignmentBaseX;
    uint16_t sourceByteCount;
    BYTE source[kMaximumSourceBytes];
};

bool Create(void* camera, const NativeApi& api, CreatedGuide& created);

float AlignLeftOrigin(void* container, float baseX, void* referenceLabel,
                      void* standaloneLabel);

} // namespace novafix::game::lr_prompt_guides::snapshot_hud_guide
