#pragma once

#include <windows.h>

#include <array>
#include <cstddef>

struct IDirect3DDevice9;

namespace novafix::performance {

struct FrameStatisticsSnapshot {
    static constexpr std::size_t kCapacity = 240;

    std::array<float, kCapacity> frameTimes{};
    std::size_t sampleCount{};
    float currentFrameMs{};
    float averageFrameMs{};
    float onePercentLowFps{};
    float worstFrameMs{};
    unsigned missedFrames{};
};

void BeginFrame(IDirect3DDevice9* device, HWND window);
void EndFrame(HRESULT result);
FrameStatisticsSnapshot CurrentFrameStatistics();
unsigned ObservedRefreshRate();
float CurrentFrameMilliseconds();
unsigned CurrentTargetRate();

} // namespace novafix::performance
