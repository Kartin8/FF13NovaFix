#include "performance/frame_limiter.h"

#include "diagnostics/log.h"
#include "game/shared/timing/frame_pacing.h"
#include "settings/performance_settings.h"

#include <windows.h>
#include <timeapi.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <optional>

namespace novafix::performance {
namespace {

constexpr DWORD kCreateWaitableTimerHighResolution = 0x00000002u;
constexpr double kSpinWindowSeconds = 0.0005;

class FrameSchedule {
public:
    void SetFrequency(std::int64_t frequency) {
        frequency_ = frequency;
        Reset();
    }

    void Reset() {
        nextDeadline_ = 0.0;
        rateNumerator_ = 0;
        rateDenominator_ = 0;
    }

    std::optional<std::int64_t> NextDeadline(
        std::int64_t now, std::uint64_t rateNumerator,
        std::uint64_t rateDenominator, bool alignAfterMiss) {
        if (frequency_ <= 0 || rateNumerator == 0u || rateDenominator == 0u) {
            Reset();
            return std::nullopt;
        }

        const double period = static_cast<double>(frequency_) *
                              static_cast<double>(rateDenominator) /
                              static_cast<double>(rateNumerator);
        const double current = static_cast<double>(now);
        const bool missedDeadline = current > nextDeadline_;
        const bool clockMovedBackward = current + period * 4.0 < nextDeadline_;
        if (rateNumerator_ != rateNumerator ||
            rateDenominator_ != rateDenominator || nextDeadline_ <= 0.0 ||
            clockMovedBackward || (missedDeadline && !alignAfterMiss)) {
            rateNumerator_ = rateNumerator;
            rateDenominator_ = rateDenominator;
            nextDeadline_ = current + period;
            return std::nullopt;
        }

        if (missedDeadline) {
            const double missedPeriods =
                std::floor((current - nextDeadline_) / period) + 1.0;
            nextDeadline_ += missedPeriods * period;
            // We already missed this frame's target. Keep absolute phase so later
            // frames recover without dropping to a lower refresh divisor.
            return std::nullopt;
        }

        const std::int64_t deadline =
            static_cast<std::int64_t>(std::llround(nextDeadline_));
        nextDeadline_ += period;
        return deadline;
    }

private:
    std::int64_t frequency_{};
    double nextDeadline_{};
    std::uint64_t rateNumerator_{};
    std::uint64_t rateDenominator_{};
};

struct LoggedPolicy {
    bool valid{};
    bool shouldWait{};
    FramePacingSite site{FramePacingSite::Presentation};
    unsigned refreshRate{};
    unsigned frameRateLimit{};
    settings::VSyncMode vsyncMode{settings::VSyncMode::GameDefault};

    bool operator==(const LoggedPolicy&) const = default;
};

INIT_ONCE g_timerOnce = INIT_ONCE_STATIC_INIT;
HANDLE g_timer = nullptr;
LARGE_INTEGER g_frequency{};
FrameSchedule g_schedule;
SRWLOCK g_pacingLock = SRWLOCK_INIT;
LoggedPolicy g_loggedPolicy{};
std::atomic_bool g_scheduleArmed{false};
FramePacingSite g_scheduleSite = FramePacingSite::Presentation;

bool ExternalLimiterShouldWait(const settings::PerformanceSettings& settings,
                               unsigned observedRefreshRate) {
    if (settings.frameRateLimit == 0) return false;
    if (settings.vsyncMode != settings::VSyncMode::On ||
        observedRefreshRate == 0) {
        return true;
    }
    return settings.frameRateLimit < observedRefreshRate;
}

BOOL CALLBACK InitializeTimer(PINIT_ONCE, PVOID, PVOID*) {
    QueryPerformanceFrequency(&g_frequency);
    g_schedule.SetFrequency(g_frequency.QuadPart);
    g_timer = CreateWaitableTimerExW(nullptr, nullptr,
                                     kCreateWaitableTimerHighResolution,
                                     TIMER_MODIFY_STATE | SYNCHRONIZE);
    if (!g_timer) {
        timeBeginPeriod(1u);
        g_timer = CreateWaitableTimerW(nullptr, FALSE, nullptr);
    }
    return TRUE;
}

void WaitUntil(std::int64_t deadline) {
    for (;;) {
        LARGE_INTEGER counter{};
        QueryPerformanceCounter(&counter);
        const std::int64_t remaining = deadline - counter.QuadPart;
        if (remaining <= 0) return;

        const double seconds = static_cast<double>(remaining) /
                               static_cast<double>(g_frequency.QuadPart);
        if (seconds > kSpinWindowSeconds) {
            const double timerSeconds = seconds - kSpinWindowSeconds;
            if (g_timer) {
                LARGE_INTEGER due{};
                due.QuadPart = -std::max<LONGLONG>(
                    1, static_cast<LONGLONG>(timerSeconds * 10000000.0));
                if (SetWaitableTimer(g_timer, &due, 0, nullptr, nullptr, FALSE)) {
                    WaitForSingleObject(g_timer, INFINITE);
                    continue;
                }
            }

            const DWORD milliseconds = static_cast<DWORD>(timerSeconds * 1000.0);
            if (milliseconds > 0) {
                Sleep(milliseconds);
                continue;
            }
        }

        if (seconds > 0.00015) {
            SwitchToThread();
        } else {
            YieldProcessor();
        }
    }
}

} // namespace

void PaceFrame(HWND gameWindow, unsigned observedRefreshRate,
               FramePacingSite site) {
    const bool gameBoundaryOwned =
        game::frame_pacing::UsesGameBoundaryPacing();
    if ((site == FramePacingSite::Presentation && gameBoundaryOwned) ||
        (site == FramePacingSite::Xiii2GameBoundary &&
         !gameBoundaryOwned)) {
        return;
    }

    const settings::PerformanceSettings settings = settings::ActivePerformance();
    const bool shouldWait = ExternalLimiterShouldWait(settings, observedRefreshRate);
    const LoggedPolicy currentPolicy{
        true, shouldWait, site, observedRefreshRate,
        settings.frameRateLimit, settings.vsyncMode,
    };
    if (g_loggedPolicy != currentPolicy) {
        g_loggedPolicy = currentPolicy;
        Log("Frame limiter policy: site=%s wait=%d limit=%u refresh=%u vsync=%u",
            site == FramePacingSite::Xiii2GameBoundary
                ? "xiii2-game-boundary" : "presentation",
            shouldWait, settings.frameRateLimit, observedRefreshRate,
            static_cast<unsigned>(settings.vsyncMode));
    }

    const bool activeWait = shouldWait &&
        game::frame_pacing::IsActive() && gameWindow && !IsIconic(gameWindow);
    if (!activeWait) {
        if (!g_scheduleArmed.load(std::memory_order_acquire)) return;
        AcquireSRWLockExclusive(&g_pacingLock);
        if (g_scheduleArmed.exchange(false, std::memory_order_acq_rel)) {
            g_schedule.Reset();
        }
        ReleaseSRWLockExclusive(&g_pacingLock);
        return;
    }

    InitOnceExecuteOnce(&g_timerOnce, &InitializeTimer, nullptr, nullptr);
    AcquireSRWLockExclusive(&g_pacingLock);
    if (!g_scheduleArmed.load(std::memory_order_relaxed) ||
        g_scheduleSite != site) {
        g_schedule.Reset();
        g_scheduleSite = site;
    }
    g_scheduleArmed.store(true, std::memory_order_release);
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    const bool align = site == FramePacingSite::Xiii2GameBoundary;
    const std::uint64_t rateNum = (align && settings.frameRateLimit == 60u)
        ? 60000u : settings.frameRateLimit;
    const std::uint64_t rateDen = (align && settings.frameRateLimit == 60u)
        ? 1001u : 1u;
    const auto deadline = g_schedule.NextDeadline(
        now.QuadPart, rateNum, rateDen, align);
    ReleaseSRWLockExclusive(&g_pacingLock);
    if (deadline) WaitUntil(*deadline);
}

} // namespace novafix::performance
