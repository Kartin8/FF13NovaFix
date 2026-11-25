#pragma once

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <memory>
#include <type_traits>
#include <utility>

extern "C" int __cdecl NovaFixInvokeGuarded(
    void (__cdecl* callback)(void*), void* context,
    unsigned long* exceptionCode);

namespace novafix::guarded_call {

template <typename Function>
bool Run(Function&& function, unsigned long* exceptionCode = nullptr) noexcept {
    using StoredFunction = std::remove_reference_t<Function>;
    auto thunk = [](void* context) {
        (*static_cast<StoredFunction*>(context))();
    };

    unsigned long ignored{};
    return NovaFixInvokeGuarded(thunk, std::addressof(function),
                               exceptionCode ? exceptionCode : &ignored) != 0;
}

template <typename Result, typename Function>
Result ResultOr(Function&& function, Result fallback,
                unsigned long* exceptionCode = nullptr) noexcept {
    Result result = std::move(fallback);
    Run([&] { result = function(); }, exceptionCode);
    return result;
}

template <typename Struct>
bool CopySizedStruct(const void* source, std::size_t requiredSize,
                     Struct* destination, unsigned long* exceptionCode = nullptr,
                     std::size_t maximumSize = SIZE_MAX) noexcept {
    if (!source || !destination) return false;
    return ResultOr<bool>([&] {
        const auto* typed = static_cast<const Struct*>(source);
        if (typed->structSize < requiredSize || typed->structSize > maximumSize) {
            return false;
        }
        std::memset(destination, 0, sizeof(*destination));
        std::memcpy(destination, typed,
                    (std::min)(static_cast<std::size_t>(typed->structSize),
                               sizeof(*destination)));
        return true;
    }, false, exceptionCode);
}

} // namespace novafix::guarded_call
