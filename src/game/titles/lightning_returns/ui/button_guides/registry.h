#pragma once

#include <stddef.h>
#include <stdint.h>

namespace novafix::game {
class ImageView;
}

namespace novafix::game::lr_prompt_guides {

bool Install(const ImageView& image);
bool Revert();
void BeginRefresh(uint32_t generation);
size_t RebuildMissing(uint32_t generation);

} // namespace novafix::game::lr_prompt_guides
