#pragma once

#include "input/activity.h"

namespace novafix::game::lr_prompts {

bool Initialize();
input::NativePromptMode CurrentMode();
bool UsesOppositeConfirmLayout();

} // namespace novafix::game::lr_prompts
