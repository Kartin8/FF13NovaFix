#include "performance/frame_metrics.h"

#include "settings/performance_settings.h"

#include <d3d9.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>

namespace novafix::performance {
namespace {

class FrameStatistics {
public:
    void Add(float frameMs, float cpuMs, float presentMs, unsigned targetRate) {
        if (!std::isfinite(frameMs) || frameMs <= 0.0f || frameMs > 10000.0f) return;

        frameTimes_[next_] = frameMs;
        cpuTimes_[next_] = std::clamp(cpuMs, 0.0f, frameMs);
        presentTimes_[next_] = std::clamp(presentMs, 0.0f, frameMs);
        const float targetMs = targetRate ? 1000.0f / static_cast<float>(targetRate) : 0.0f;
        missed_[next_] = targetMs > 0.0f && frameMs > targetMs * 1.5f;
        next_ = (next_ + 1) % FrameStatisticsSnapshot::kCapacity;
        count_ = std::min(count_ + 1, FrameStatisticsSnapshot::kCapacity);
    }

    FrameStatisticsSnapshot Snapshot() const {
        FrameStatisticsSnapshot result{};
        result.sampleCount = count_;
        if (!count_) return result;

        const std::size_t oldest = count_ == FrameStatisticsSnapshot::kCapacity ? next_ : 0;
        std::array<float, FrameStatisticsSnapshot::kCapacity> sorted{};
        float frameTotal = 0.0f;
        float cpuTotal = 0.0f;
        float presentTotal = 0.0f;
        for (std::size_t i = 0; i < count_; ++i) {
            const std::size_t source = (oldest + i) % FrameStatisticsSnapshot::kCapacity;
            const float frame = frameTimes_[source];
            const float cpu = cpuTimes_[source];
            const float present = presentTimes_[source];
            result.frameTimes[i] = frame;
            result.cpuTimes[i] = cpu;
            result.presentTimes[i] = present;
            sorted[i] = frame;
            frameTotal += frame;
            cpuTotal += cpu;
            presentTotal += present;
            result.worstFrameMs = std::max(result.worstFrameMs, frame);
            if (missed_[source]) ++result.missedFrames;
        }
        const float invCount = 1.0f / static_cast<float>(count_);
        result.currentFrameMs = result.frameTimes[count_ - 1];
        result.averageFrameMs = frameTotal * invCount;
        result.currentCpuMs = result.cpuTimes[count_ - 1];
        result.averageCpuMs = cpuTotal * invCount;
        result.currentPresentMs = result.presentTimes[count_ - 1];
        result.averagePresentMs = presentTotal * invCount;

        std::sort(sorted.begin(), sorted.begin() + static_cast<std::ptrdiff_t>(count_));
        const std::size_t slowCount = std::max<std::size_t>(
            1, static_cast<std::size_t>(std::ceil(static_cast<double>(count_) * 0.01)));
        float slowTotal = 0.0f;
        for (std::size_t i = count_ - slowCount; i < count_; ++i) slowTotal += sorted[i];
        const float slowAverage = slowTotal / static_cast<float>(slowCount);
        if (slowAverage > 0.0f) result.onePercentLowFps = 1000.0f / slowAverage;
        return result;
    }

private:
    std::array<float, FrameStatisticsSnapshot::kCapacity> frameTimes_{};
    std::array<float, FrameStatisticsSnapshot::kCapacity> cpuTimes_{};
    std::array<float, FrameStatisticsSnapshot::kCapacity> presentTimes_{};
    std::array<bool, FrameStatisticsSnapshot::kCapacity> missed_{};
    std::size_t next_{};
    std::size_t count_{};
};

INIT_ONCE g_initializeOnce = INIT_ONCE_STATIC_INIT;
LARGE_INTEGER g_frequency{};
SRWLOCK g_lock = SRWLOCK_INIT;
FrameStatistics g_statistics;
std::int64_t g_lastBegin{};
unsigned g_pendingTarget{};
std::atomic_bool g_lastPresentSucceeded{false};
std::atomic<std::int64_t> g_lastPresentTicks{0};
bool g_previousActive{};
std::atomic_uint g_refreshRate{0};
std::atomic<float> g_currentFrameMs{0.0f};
std::atomic_uint g_targetRate{0};
ULONGLONG g_lastRefreshQuery{};

BOOL CALLBACK Initialize(PINIT_ONCE, PVOID, PVOID*) {
    QueryPerformanceFrequency(&g_frequency);
    return TRUE;
}

float Milliseconds(std::int64_t ticks) {
    if (g_frequency.QuadPart <= 0) return 0.0f;
    return static_cast<float>(static_cast<double>(ticks) * 1000.0 /
                              static_cast<double>(g_frequency.QuadPart));
}

unsigned EffectiveTarget(const settings::PerformanceSettings& profile, unsigned refreshRate) {
    if (profile.vsyncMode == settings::VSyncMode::On && refreshRate &&
        (profile.frameRateLimit == 0 || profile.frameRateLimit >= refreshRate)) {
        return refreshRate;
    }
    return profile.frameRateLimit ? profile.frameRateLimit : refreshRate;
}

void RefreshDisplayMode(IDirect3DDevice9* device) {
    const ULONGLONG now = GetTickCount64();
    if (!device || now - g_lastRefreshQuery < 1000) return;
    g_lastRefreshQuery = now;
    D3DDISPLAYMODE mode{};
    if (SUCCEEDED(device->GetDisplayMode(0, &mode)) && mode.RefreshRate) {
        g_refreshRate.store(mode.RefreshRate, std::memory_order_relaxed);
    }
}

} // namespace

void BeginFrame(IDirect3DDevice9* device, HWND window) {
    InitOnceExecuteOnce(&g_initializeOnce, &Initialize, nullptr, nullptr);
    RefreshDisplayMode(device);
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    const bool active = window && GetForegroundWindow() == window && !IsIconic(window);
    const unsigned refresh = g_refreshRate.load(std::memory_order_relaxed);
    const unsigned target = EffectiveTarget(settings::ActivePerformance(), refresh);
    const bool lastPresentSucceeded =
        g_lastPresentSucceeded.load(std::memory_order_acquire);

    AcquireSRWLockExclusive(&g_lock);
    float frameMs = 0.0f;
    if (active && g_previousActive && g_lastBegin) {
        frameMs = Milliseconds(now.QuadPart - g_lastBegin);
        if (frameMs > 1000.0f) frameMs = 0.0f;
        if (lastPresentSucceeded && frameMs > 0.0f) {
            const std::int64_t endTick =
                g_lastPresentTicks.load(std::memory_order_acquire);
            const float presentMs =
                (endTick > g_lastBegin && endTick <= now.QuadPart)
                    ? Milliseconds(endTick - g_lastBegin)
                    : 0.0f;
            const float cpuMs = std::max(0.0f, frameMs - presentMs);
            g_statistics.Add(frameMs, cpuMs, presentMs, g_pendingTarget);
        }
    }
    g_pendingTarget = target;
    g_currentFrameMs.store(frameMs, std::memory_order_relaxed);
    g_targetRate.store(target, std::memory_order_relaxed);
    g_lastBegin = now.QuadPart;
    g_previousActive = active;
    ReleaseSRWLockExclusive(&g_lock);
}

void EndFrame(HRESULT result) {
    LARGE_INTEGER end{};
    QueryPerformanceCounter(&end);
    g_lastPresentTicks.store(end.QuadPart, std::memory_order_release);
    g_lastPresentSucceeded.store(SUCCEEDED(result), std::memory_order_release);
}

FrameStatisticsSnapshot CurrentFrameStatistics() {
    AcquireSRWLockShared(&g_lock);
    const FrameStatisticsSnapshot result = g_statistics.Snapshot();
    ReleaseSRWLockShared(&g_lock);
    return result;
}

unsigned ObservedRefreshRate() {
    return g_refreshRate.load(std::memory_order_relaxed);
}

float CurrentFrameMilliseconds() {
    return g_currentFrameMs.load(std::memory_order_relaxed);
}

unsigned CurrentTargetRate() {
    return g_targetRate.load(std::memory_order_relaxed);
}

} // namespace novafix::performance
