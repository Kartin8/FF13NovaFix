#pragma once

#include "settings/input_settings.h"

#include <cstdint>

namespace novafix::input {

enum class InputSource : unsigned char {
    None,
    KeyboardMouse,
    Controller,
};

enum class NativePromptMode : int {
    Controller = 0,
    Keyboard = 1,
    Unknown = -1,
};

inline constexpr std::uint64_t kAutomaticPromptSwitchDebounceMs = 42u;

void NotifyActivity(InputSource source);
InputSource LatestActivity();
NativePromptMode ResolvePromptMode(settings::PromptMode preference,
                                   InputSource source);

} // namespace novafix::input
