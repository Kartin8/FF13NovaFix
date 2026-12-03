#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <span>

namespace novafix::game {

inline bool CopyBoundedPromptSource(
    const void* source, std::span<std::byte> output,
    std::uint16_t& byteCount) {
    byteCount = 0u;
    if (!source || output.empty()) return false;

    const auto* const bytes = static_cast<const std::byte*>(source);
    std::size_t offset = 0u;
    while (offset < output.size()) {
        const auto first = std::to_integer<unsigned char>(bytes[offset]);
        output[offset] = bytes[offset];
        if (first == 0u) {
            byteCount = static_cast<std::uint16_t>(offset + 1u);
            return true;
        }
        if ((first & 0x80u) == 0u) {
            ++offset;
            continue;
        }
        if (offset + 1u >= output.size()) return false;
        output[offset + 1u] = bytes[offset + 1u];
        offset += 2u;
    }
    return false;
}

// Keep captured rich-text bytes at fixed, permanent addresses (std::deque never
// relocates existing records) because Crystal Tools RenderText stores the raw
// source pointer internally ([renderText + 0x168]) during text rebuilds.
// Locking stays with the caller because XIII and XIII-2 enter these rebuilds under different locks.
template <typename Record, std::size_t Capacity, std::size_t BucketCount>
class PromptSourceStore {
public:
    struct Lookup {
        std::size_t bucket{BucketCount};
        std::size_t record{Capacity};

        bool found() const { return record < Capacity; }
    };

    static_assert(BucketCount > Capacity);
    static_assert((BucketCount & (BucketCount - 1u)) == 0u);
    static_assert(Capacity < 0xFFFFu);

    bool MayContain(const void* renderText) const {
        if (!renderText) return false;
        return hint_[HintIndex(renderText)].load(std::memory_order_acquire) != 0u;
    }

    Lookup Find(const void* renderText) const {
        if (!renderText || records_.empty()) return {};

        std::size_t bucket = Hash(renderText);
        for (std::size_t probe = 0u; probe < BucketCount; ++probe) {
            const std::uint16_t token = index_[bucket];
            if (token == kEmptyBucket) {
                return {bucket, Capacity};
            }
            const std::size_t record = static_cast<std::size_t>(token - 1u);
            if (record < records_.size() &&
                records_[record].renderText == renderText) {
                return {bucket, record};
            }
            bucket = (bucket + 1u) & (BucketCount - 1u);
        }

        return {};
    }

    Record* Insert(void* renderText, const Lookup& lookup) {
        if (!renderText) return nullptr;
        if (lookup.found()) return &records_[lookup.record];

        std::size_t bucket = lookup.bucket;
        if (bucket >= BucketCount) {
            bucket = Hash(renderText);
            for (std::size_t probe = 0u; probe < BucketCount; ++probe) {
                if (index_[bucket] == kEmptyBucket) break;
                bucket = (bucket + 1u) & (BucketCount - 1u);
            }
            if (index_[bucket] != kEmptyBucket) return nullptr;
        }

        std::size_t recordIndex = Capacity;
        if (freeCount_ != 0u) {
            recordIndex = free_[--freeCount_];
        } else if (records_.size() < Capacity) {
            recordIndex = records_.size();
            records_.emplace_back();
        }
        if (recordIndex >= Capacity) return nullptr;

        Record& record = records_[recordIndex];
        record.renderText = renderText;
        record.byteCount = 0u;
        index_[bucket] = static_cast<std::uint16_t>(recordIndex + 1u);
        hint_[HintIndex(renderText)].fetch_add(1u, std::memory_order_release);
        return &record;
    }

    void Erase(const Lookup& lookup) {
        if (!lookup.found() || lookup.bucket >= BucketCount) return;

        Record& record = records_[lookup.record];
        if (record.renderText) {
            hint_[HintIndex(record.renderText)].fetch_sub(
                1u, std::memory_order_release);
        }
        record.renderText = nullptr;
        record.byteCount = 0u;
        // Close the probe gap without moving captured text buffers
        std::size_t gap = lookup.bucket;
        for (std::size_t bucket = (gap + 1u) & (BucketCount - 1u);
             index_[bucket] != kEmptyBucket;
             bucket = (bucket + 1u) & (BucketCount - 1u)) {
            const std::size_t home = Hash(records_[index_[bucket] - 1u].renderText);
            if (((gap - home) & (BucketCount - 1u)) <
                ((bucket - home) & (BucketCount - 1u))) {
                index_[gap] = index_[bucket];
                gap = bucket;
            }
        }
        index_[gap] = kEmptyBucket;
        if (freeCount_ < free_.size()) {
            free_[freeCount_++] =
                static_cast<std::uint16_t>(lookup.record);
        }
    }

    void Clear() {
        records_.clear();
        index_.fill(kEmptyBucket);
        free_.fill(0u);
        freeCount_ = 0u;
        for (auto& slot : hint_) {
            slot.store(0u, std::memory_order_release);
        }
    }

    Record& At(std::size_t index) { return records_[index]; }
    const Record& At(std::size_t index) const { return records_[index]; }
    std::size_t AllocatedCount() const { return records_.size(); }

private:
    static constexpr std::uint16_t kEmptyBucket = 0u;
    static constexpr std::size_t kHintSlots = 256u;

    static std::size_t Hash(const void* renderText) {
        std::uintptr_t value = reinterpret_cast<std::uintptr_t>(renderText);
        value >>= 4u;
        value ^= value >> 16u;
        value *= static_cast<std::uintptr_t>(0x7FEB352Du);
        value ^= value >> 15u;
        return static_cast<std::size_t>(value) & (BucketCount - 1u);
    }

    static std::size_t HintIndex(const void* renderText) {
        return Hash(renderText) & (kHintSlots - 1u);
    }

    std::deque<Record> records_;
    std::array<std::uint16_t, BucketCount> index_{};
    std::array<std::uint16_t, Capacity> free_{};
    std::array<std::atomic_uint16_t, kHintSlots> hint_{};
    std::size_t freeCount_{};
};

} // namespace novafix::game
