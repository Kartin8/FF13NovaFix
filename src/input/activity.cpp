#include "input/activity.h"

#include <atomic>

namespace novafix::input {
namespace {

std::atomic<InputSource> g_source{InputSource::None};

} // namespace

void NotifyActivity(InputSource source) {
    if (source == InputSource::None) return;
    if (g_source.load(std::memory_order_relaxed) == source) return;
    g_source.store(source, std::memory_order_release);
}

InputSource LatestActivity() {
    return g_source.load(std::memory_order_acquire);
}

NativePromptMode ResolvePromptMode(settings::PromptMode preference,
                                   InputSource source) {
    if (preference == settings::PromptMode::Controller) {
        return NativePromptMode::Controller;
    }
    if (preference == settings::PromptMode::Keyboard) {
        return NativePromptMode::Keyboard;
    }
    if (source == InputSource::Controller) return NativePromptMode::Controller;
    if (source == InputSource::KeyboardMouse) return NativePromptMode::Keyboard;
    return NativePromptMode::Unknown;
}

} // namespace novafix::input
