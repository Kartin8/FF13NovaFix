#pragma once

#include "input/axis_activity.h"

#include <windows.h>

#ifndef DIRECTINPUT_VERSION
#define DIRECTINPUT_VERSION 0x0800
#endif
#include <dinput.h>

#include <array>
#include <cstddef>
#include <cstdint>

namespace novafix::input {

constexpr std::size_t kDirectInputAxisCount = 8;
using DirectInputNeutralAxes = std::array<std::int32_t, kDirectInputAxisCount>;

struct DirectInputStateObservation {
    bool active{};
    bool comparable{};
    bool changed{};
};

class DirectInputStateTracker {
public:
    DirectInputStateObservation ObserveKeyboard(DWORD size, const void* data);
    DirectInputStateObservation ObserveMouse(DWORD size, const void* data);
    DirectInputStateObservation ObserveController(
        DWORD size, const void* data, bool classifyChange);

    void ConfigureControllerRange(std::int32_t minimum, std::int32_t maximum) {
        axes_.ConfigureRange(minimum, maximum);
    }
    void NeutralizeController(DWORD size, void* data) const;
    void NeutralizeControllerMovement(DWORD size, void* data) const;
    void Reset();

private:
    struct Sample {
        const unsigned char* current{};
        DWORD size{};
        bool comparable{};
    };

    Sample BeginSample(DWORD size, const void* data);
    void CommitSample(const Sample& sample);

    std::array<unsigned char, sizeof(DIJOYSTATE2)> previous_{};
    DWORD previousSize_{};
    bool hasPrevious_{};
    AxisActivityTracker axes_;
    DirectInputNeutralAxes neutralAxes_{};
    bool hasNeutralAxes_{};
};

} // namespace novafix::input
