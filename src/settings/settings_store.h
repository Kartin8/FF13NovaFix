#pragma once

#include <windows.h>

#include <atomic>
#include <cstdint>

namespace novafix::settings {

// Shared INIT_ONCE + SRWLOCK + generation-cached store for settings structs.
// Each settings struct type T gets its own thread-local snapshot cache.
template <typename T>
class SettingsStore {
public:
    using LoadFn = T (*)();

    void EnsureLoaded(LoadFn load) {
        if (loaded_.load(std::memory_order_acquire)) return;
        LoadContext context{this, load};
        InitOnceExecuteOnce(&loadOnce_, &RunLoad, &context, nullptr);
    }

    T Active(LoadFn load) {
        EnsureLoaded(load);
        thread_local std::uint32_t cachedGeneration{};
        thread_local T cached{};
        const std::uint32_t generation =
            generation_.load(std::memory_order_acquire);
        if (cachedGeneration == generation) return cached;

        AcquireSRWLockShared(&lock_);
        cached = active_;
        cachedGeneration = generation_.load(std::memory_order_relaxed);
        ReleaseSRWLockShared(&lock_);
        return cached;
    }

    T Stored(LoadFn load) {
        EnsureLoaded(load);
        AcquireSRWLockShared(&lock_);
        const T value = stored_;
        ReleaseSRWLockShared(&lock_);
        return value;
    }

    template <typename ApplyLiveFn>
    void Preview(LoadFn load, const T& value, ApplyLiveFn&& applyLive) {
        EnsureLoaded(load);
        AcquireSRWLockExclusive(&lock_);
        applyLive(active_, value);
        generation_.fetch_add(1u, std::memory_order_release);
        ReleaseSRWLockExclusive(&lock_);
    }

    template <typename ApplyLiveFn>
    void CommitSaved(LoadFn load, const T& value, ApplyLiveFn&& applyLive) {
        EnsureLoaded(load);
        AcquireSRWLockExclusive(&lock_);
        stored_ = value;
        applyLive(active_, value);
        generation_.fetch_add(1u, std::memory_order_release);
        ReleaseSRWLockExclusive(&lock_);
    }

private:
    struct LoadContext {
        SettingsStore* store;
        LoadFn load;
    };

    static BOOL CALLBACK RunLoad(PINIT_ONCE, PVOID parameter, PVOID*) {
        auto* const context = static_cast<LoadContext*>(parameter);
        const T value = context->load();
        context->store->active_ = value;
        context->store->stored_ = value;
        context->store->loaded_.store(true, std::memory_order_release);
        return TRUE;
    }

    INIT_ONCE loadOnce_ = INIT_ONCE_STATIC_INIT;
    SRWLOCK lock_ = SRWLOCK_INIT;
    T active_{};
    T stored_{};
    std::atomic_uint32_t generation_{1u};
    std::atomic_bool loaded_{false};
};

} // namespace novafix::settings
