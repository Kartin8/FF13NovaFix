#pragma once

#include <atomic>
#include <cstdint>

namespace novafix::game::frame_pacing {

namespace state {

inline std::atomic_bool ownershipActive{};
inline std::atomic_bool highRefreshPresentationActive{};
inline std::atomic_bool gameBoundaryPacingActive{};
inline std::atomic_uint32_t appliedPresentationDeltaTicks{};

} // namespace state

inline bool IsActive() noexcept {
    return state::ownershipActive.load(std::memory_order_acquire);
}

// Some game tasks keep their original fixed scheduler step even when presentation is uncapped.
// Consumers that read that step directly can use the measured frame delta instead.
inline bool IsHighRefreshPresentationActive() noexcept {
    return state::highRefreshPresentationActive.load(std::memory_order_acquire);
}

// XIII-2 can pace at the game frame boundary instead of Present.
// Only one limiter site should be active at a time.
inline bool UsesGameBoundaryPacing() noexcept {
    return state::gameBoundaryPacingActive.load(std::memory_order_acquire);
}

inline std::uint32_t AppliedPresentationDeltaTicks() noexcept {
    return state::appliedPresentationDeltaTicks.load(std::memory_order_acquire);
}

} // namespace novafix::game::frame_pacing
