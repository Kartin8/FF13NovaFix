#include "patch/relative_branch.h"

#include "game/core/image_view.h"
#include "patch/transaction.h"

#include <cstring>
#include <limits>
#include <span>

namespace novafix::patch {

std::optional<std::array<std::byte, 5>> EncodeRelativeCall32(
    std::uintptr_t instruction, std::uintptr_t destination) {
    if (instruction > (std::numeric_limits<std::uintptr_t>::max)() - 5u) {
        return std::nullopt;
    }

    // On 32-bit x86, near CALL rel32 wraps modulo 2^32, so any 32-bit target is reachable.
    const std::uint32_t relative =
        static_cast<std::uint32_t>(destination - (instruction + 5u));

    std::array<std::byte, 5> encoded{};
    encoded[0] = std::byte{0xE8};
    std::memcpy(encoded.data() + 1u, &relative, sizeof(relative));
    return encoded;
}

bool AddRelativeCalls(Transaction& transaction, const game::ImageView& image,
                      std::span<const RelativeCallSite> sites,
                      const void* destination) {
    for (const RelativeCallSite& site : sites) {
        const auto address = image.At(site.rva, site.expected.size());
        if (!address) return false;
        const auto replacement = EncodeRelativeCall32(
            reinterpret_cast<std::uintptr_t>(address->data()),
            reinterpret_cast<std::uintptr_t>(destination));
        if (!replacement ||
            !transaction.Add(
                site.rva, std::as_bytes(std::span{site.expected}),
                *replacement)) {
            return false;
        }
    }
    return true;
}

} // namespace novafix::patch
