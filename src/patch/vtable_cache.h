#pragma once

#include "patch/pointer_hook.h"

#include <windows.h>

#include <atomic>
#include <cstddef>
#include <deque>

namespace novafix::patch {

template <typename Function>
inline bool InstallVtableSlot(bool enabled, const char* feature, void** table,
                              std::size_t index, void* replacement,
                              Function& destination,
                              registry::ClaimId* claim) {
    static_assert(sizeof(Function) == sizeof(void*));
    if (!enabled) return false;
    return ReplaceVtableSlot(
        feature, table, index, replacement,
        reinterpret_cast<void**>(&destination), claim);
}

template <typename Record, std::size_t FastSlots = 4u>
class VtableCache {
public:
    __forceinline const Record* Find(const void* comObject) const {
        if (!comObject) return nullptr;
        void** const table = *reinterpret_cast<void** const*>(comObject);
        if (!table) return nullptr;
        if (table == fastTables_[0].load(std::memory_order_acquire)) {
            return fastRecords_[0].load(std::memory_order_relaxed);
        }
        for (std::size_t i = 1u; i < FastSlots; ++i) {
            if (table == fastTables_[i].load(std::memory_order_acquire)) {
                return fastRecords_[i].load(std::memory_order_relaxed);
            }
        }
        return FindSlow(table);
    }

    const Record* FindByTable(void** table) const {
        if (!table) return nullptr;
        for (std::size_t i = 0u; i < FastSlots; ++i) {
            if (table == fastTables_[i].load(std::memory_order_acquire)) {
                return fastRecords_[i].load(std::memory_order_relaxed);
            }
        }
        return FindSlow(table);
    }

    // Registers a new record for `table` if absent. `initializer(Record&)` runs
    // under the exclusive lock and returns true to keep/publish the record.
    template <typename Initializer>
    bool RegisterIfAbsent(void** table, Initializer&& initializer) {
        if (!table) return false;
        AcquireSRWLockExclusive(&lock_);
        for (const auto& candidate : records_) {
            if (candidate.vtable == table) {
                ReleaseSRWLockExclusive(&lock_);
                return false;
            }
        }
        records_.emplace_back();
        Record& record = records_.back();
        record.vtable = table;
        const bool keep = initializer(record);
        if (keep) {
            CacheFastLocked(table, &record);
        } else {
            records_.pop_back();
        }
        ReleaseSRWLockExclusive(&lock_);
        return keep;
    }

    template <typename Visitor>
    void ForEachShared(Visitor&& visitor) const {
        AcquireSRWLockShared(&lock_);
        for (const auto& record : records_) {
            visitor(record);
        }
        ReleaseSRWLockShared(&lock_);
    }

private:
    __declspec(noinline) const Record* FindSlow(void** table) const {
        const Record* result{};
        AcquireSRWLockShared(&lock_);
        for (const auto& record : records_) {
            if (record.vtable == table) {
                result = &record;
                break;
            }
        }
        ReleaseSRWLockShared(&lock_);
        return result;
    }

    void CacheFastLocked(void** table, const Record* record) {
        for (std::size_t i = 0u; i < FastSlots; ++i) {
            void** const existing = fastTables_[i].load(std::memory_order_relaxed);
            if (existing == table) return;
            if (!existing) {
                fastRecords_[i].store(record, std::memory_order_relaxed);
                fastTables_[i].store(table, std::memory_order_release);
                return;
            }
        }
    }

    std::deque<Record> records_;
    mutable SRWLOCK lock_ = SRWLOCK_INIT;
    std::atomic<void**> fastTables_[FastSlots]{};
    std::atomic<const Record*> fastRecords_[FastSlots]{};
};

} // namespace novafix::patch
