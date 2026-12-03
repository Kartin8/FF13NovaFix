#pragma once

#include <cstddef>

namespace novafix::game {
class ImageView;
}

namespace novafix::game::ff13_prompt_layout_registry {

bool Install(const ImageView& image);
bool InstallLifetimeObserver();
bool Revert();
void Refresh();

} // namespace novafix::game::ff13_prompt_layout_registry
