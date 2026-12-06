#pragma once

#include "settings/input_settings.h"

namespace novafix::input::overlay_gamepad {

bool PollToggle(settings::OverlayGamepadHotkey binding, bool menuOpen);
void FeedNavigation();
float RightStickScrollY();
void HoldUntilReleased();
bool CapturesInput();
void ClearCapture();
void NotifyDeviceTopologyChanged();

} // namespace novafix::input::overlay_gamepad
