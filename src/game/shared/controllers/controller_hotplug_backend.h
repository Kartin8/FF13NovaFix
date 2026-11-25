#pragma once

namespace novafix::game::controller_hotplug::backend {

bool Initialize();

// Requests a reconnect after a Win32 device-topology message. Always executed
// by the title's native input path.
void NotifyTopologyChanged();
void Pump();

} // namespace novafix::game::controller_hotplug::backend
