#pragma once

#include "patch/registry.h"

#include <cstddef>
#include <string_view>

namespace novafix::patch {

bool InstallPointerHook(std::string_view feature, void** slot, void* replacement,
                        void** original, registry::Kind kind,
                        registry::ClaimId* claim = nullptr);

} // namespace novafix::patch

namespace novafix {

inline bool ReplaceVtableSlot(std::string_view feature, void** vtable, std::size_t index,
                              void* replacement, void** original,
                              patch::registry::ClaimId* claim = nullptr) {
    if (!vtable) return false;
    return patch::InstallPointerHook(feature, &vtable[index], replacement, original,
                                     patch::registry::Kind::VtableHook, claim);
}

} // namespace novafix
