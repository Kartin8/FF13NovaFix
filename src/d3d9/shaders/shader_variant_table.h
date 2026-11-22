#pragma once

#include <windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <vector>

struct IDirect3DDevice9;

namespace novafix::d3d9 {

template <typename Shader, std::size_t Capacity = 16u>
class ShaderVariantTable {
public:
    struct RecordResult {
        bool inserted{};
        bool updatedFirst{};
        bool full{};
        unsigned count{};
    };

    template <typename AfterRecordLocked>
    RecordResult Record(IDirect3DDevice9* owner, Shader* original,
                        Shader* variant, AfterRecordLocked&& afterRecord) {
        RecordResult result{};
        if (!original || !variant) return result;

        AcquireSRWLockExclusive(&lock_);
        Entry* target{};
        for (auto& entry : entries_) {
            Shader* const recorded =
                entry.original.load(std::memory_order_relaxed);
            if (recorded == original) {
                target = &entry;
                break;
            }
            if (!recorded && !target) target = &entry;
        }
        if (target && !target->original.load(std::memory_order_relaxed)) {
            target->owner = owner;
            target->variant.store(variant, std::memory_order_relaxed);
            // Store original last with release semantics so lock-free readers
            // never observe an entry before its variant pointer is visible.
            target->original.store(original, std::memory_order_release);
            result.count = count_.fetch_add(1u, std::memory_order_acq_rel) + 1u;
            result.inserted = true;
            result.updatedFirst = (target == &entries_[0]);
        } else if (target) {
            target->owner = owner;
            Shader* const previous = target->variant.exchange(
                variant, std::memory_order_acq_rel);
            if (previous && previous != variant) {
                retired_.push_back({owner, previous});
            }
            result.count = count_.load(std::memory_order_acquire);
            result.updatedFirst = (target == &entries_[0]);
        } else {
            result.full = true;
            result.count = count_.load(std::memory_order_acquire);
        }
        if (!result.full) {
            afterRecord(result,
                        entries_[0].original.load(std::memory_order_relaxed),
                        entries_[0].variant.load(std::memory_order_relaxed));
        }
        ReleaseSRWLockExclusive(&lock_);

        if (result.full) variant->Release();
        return result;
    }

    Shader* Resolve(Shader* original, bool* matched = nullptr) const {
        if (matched) *matched = false;
        if (!original) return original;
        for (const Entry& entry : entries_) {
            if (entry.original.load(std::memory_order_acquire) != original) {
                continue;
            }
            if (matched) *matched = true;
            Shader* const variant =
                entry.variant.load(std::memory_order_acquire);
            return variant ? variant : original;
        }
        return original;
    }

    bool AnyAvailable() const {
        for (const Entry& entry : entries_) {
            if (entry.original.load(std::memory_order_acquire) &&
                entry.variant.load(std::memory_order_acquire)) {
                return true;
            }
        }
        return false;
    }

    unsigned Count() const {
        return count_.load(std::memory_order_acquire);
    }

    SRWLOCK& Lock() {
        return lock_;
    }

    template <typename AfterMutationLocked>
    void ReleaseForDevice(IDirect3DDevice9* owner,
                          AfterMutationLocked&& afterMutation) {
        std::vector<Shader*> toRelease;
        AcquireSRWLockExclusive(&lock_);
        unsigned remaining = 0u;
        Shader* firstOriginal = nullptr;
        Shader* firstVariant = nullptr;
        for (auto& entry : entries_) {
            Shader* const orig = entry.original.load(std::memory_order_relaxed);
            if (!orig) continue;
            if (!owner || entry.owner == owner) {
                entry.owner = nullptr;
                entry.original.store(nullptr, std::memory_order_release);
                if (Shader* const shader = entry.variant.exchange(
                        nullptr, std::memory_order_acq_rel)) {
                    toRelease.push_back(shader);
                }
            } else {
                if (remaining == 0u) {
                    firstOriginal = orig;
                    firstVariant = entry.variant.load(std::memory_order_relaxed);
                }
                ++remaining;
            }
        }
        count_.store(remaining, std::memory_order_release);

        std::size_t write = 0u;
        for (std::size_t read = 0u; read < retired_.size(); ++read) {
            if (!owner || retired_[read].owner == owner) {
                if (retired_[read].shader) toRelease.push_back(retired_[read].shader);
            } else {
                retired_[write++] = retired_[read];
            }
        }
        retired_.resize(write);

        afterMutation(remaining, firstOriginal, firstVariant);
        ReleaseSRWLockExclusive(&lock_);

        for (Shader* shader : toRelease) {
            if (shader) shader->Release();
        }
    }

private:
    struct Entry {
        IDirect3DDevice9* owner{};
        std::atomic<Shader*> original{nullptr};
        std::atomic<Shader*> variant{nullptr};
    };
    struct RetiredEntry {
        IDirect3DDevice9* owner{};
        Shader* shader{};
    };

    std::array<Entry, Capacity> entries_{};
    std::vector<RetiredEntry> retired_;
    std::atomic_uint count_{0u};
    SRWLOCK lock_ = SRWLOCK_INIT;
};

} // namespace novafix::d3d9
