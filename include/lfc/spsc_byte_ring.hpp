// SPDX-License-Identifier: MIT
/// @file spsc_byte_ring.hpp
/// @brief Wait-free SPSC ring for variable-length byte messages.
#pragma once

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <vector>

#include "lfc/config.hpp"

#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4324)  // padding from alignas is intentional
#endif

namespace lfc {

/// Bounded FIFO of variable-length byte messages for one producer and one
/// consumer. Typical use: logging, telemetry and packet hand-off where records
/// have different sizes and must stay contiguous.
///
/// Every operation is wait-free: each completes in a bounded number of steps
/// with no CAS loops. Capacity is rounded up to a power of two (and to at
/// least one 8-byte header) so wrap-around is a mask. Each record is
/// `[8-byte header][payload][padding to 8 bytes]` and never wraps: when the
/// unused tail of the buffer is too small, a skip marker is published with
/// the commit and the record starts at offset 0.
///
/// Header words are stored and loaded with `memcpy` so the byte buffer never
/// aliases a `uint64_t` object. Each side keeps a private cached copy of the
/// other side's index, matching `SpscRing`.
class SpscByteRing {
public:
    /// Contiguous writable payload returned by `try_reserve`. `data == nullptr`
    /// means the reservation failed; a successful empty message has
    /// `data != nullptr` and `size == 0`.
    struct WritableRegion {
        std::byte* data{nullptr};
        std::size_t size{0};

        [[nodiscard]] explicit operator bool() const noexcept { return data != nullptr; }
    };

    /// Contiguous readable payload returned by `front`. `data == nullptr`
    /// means the ring is empty; a zero-length message has `data != nullptr`
    /// and `size == 0`.
    struct ReadableRegion {
        const std::byte* data{nullptr};
        std::size_t size{0};

        [[nodiscard]] explicit operator bool() const noexcept { return data != nullptr; }
    };

    /// @param capacity_bytes Minimum buffer size in bytes; rounded up to a
    ///        power of two and to at least 8.
    /// @throws std::invalid_argument if @p capacity_bytes is zero.
    explicit SpscByteRing(std::size_t capacity_bytes)
        : capacity_(validated(capacity_bytes)),
          mask_(capacity_ - 1),
          max_message_size_(compute_max_message_size(capacity_)),
          words_(capacity_ / kAlign) {}

    SpscByteRing(const SpscByteRing&) = delete;
    SpscByteRing& operator=(const SpscByteRing&) = delete;
    SpscByteRing(SpscByteRing&&) = delete;
    SpscByteRing& operator=(SpscByteRing&&) = delete;
    ~SpscByteRing() = default;

    /// Reserves a contiguous payload of @p size bytes. Producer thread only.
    ///
    /// Size 0 is a valid empty message. A previous uncommitted reservation is
    /// discarded. The returned pointer stays valid until `commit` or the next
    /// `try_reserve`. Nothing is published until `commit`.
    ///
    /// @return The writable payload, or a false region if @p size does not fit
    ///         (including every @p size greater than `max_message_size()`).
    [[nodiscard]] WritableRegion try_reserve(std::size_t size) noexcept {
        producer_.reserved = false;
        if (size > max_message_size_) {
            return {};
        }

        const std::size_t tail = producer_.index.load(std::memory_order_relaxed);
        std::size_t skip = 0;
        std::size_t payload_offset = 0;
        if (!fits(tail, producer_.cached_other, size, skip, payload_offset)) {
            // acquire: pairs with the consumer's release store of its index, so
            // every byte counted as free has already been read and released.
            producer_.cached_other = consumer_.index.load(std::memory_order_acquire);
            if (!fits(tail, producer_.cached_other, size, skip, payload_offset)) {
                return {};
            }
        }

        producer_.reserved = true;
        producer_.reserved_size = size;
        producer_.reserved_skip = skip;
        producer_.reserved_tail = tail;
        return {payload_at(payload_offset), size};
    }

    /// Publishes the current reservation. Producer thread only.
    /// Precondition: the last `try_reserve` succeeded and has not been replaced.
    /// @p actual_size may be smaller than the reserved size (shrinking).
    void commit(std::size_t actual_size) noexcept {
        if (!producer_.reserved) {
            return;
        }
        actual_size = std::min(actual_size, producer_.reserved_size);

        const std::size_t record = record_bytes(actual_size);
        if (producer_.reserved_skip != 0) {
            // Skip marker is written only at commit, so an abandoned wrap
            // reservation never becomes visible to the consumer.
            store_header(producer_.reserved_tail & mask_, skip_header(producer_.reserved_skip));
            store_header(0, message_header(actual_size));
            // release: publishes the skip marker, header and payload; pairs
            // with the consumer's acquire load of producer_.index.
            producer_.index.store(producer_.reserved_tail + producer_.reserved_skip + record,
                                  std::memory_order_release);
        } else {
            store_header(producer_.reserved_tail & mask_, message_header(actual_size));
            // release: publishes the header and payload; pairs with the
            // consumer's acquire load of producer_.index.
            producer_.index.store(producer_.reserved_tail + record, std::memory_order_release);
        }
        producer_.reserved = false;
    }

    /// Copies one message into the ring. Producer thread only.
    /// @p data may be null only when @p size is zero.
    /// @return false if the message does not fit.
    [[nodiscard]] bool try_push(const void* data, std::size_t size) noexcept {
        const WritableRegion region = try_reserve(size);
        if (!region) {
            return false;
        }
        if (size != 0) {
            std::memcpy(region.data, data, size);
        }
        commit(size);
        return true;
    }

    /// Oldest message as a contiguous read-only region. Consumer thread only.
    /// Skip markers left by wrap-around are released internally. The payload
    /// stays valid until `pop_front()`.
    [[nodiscard]] ReadableRegion front() noexcept {
        for (;;) {
            const std::size_t head = consumer_.index.load(std::memory_order_relaxed);
            if (head == consumer_.cached_other) {
                // acquire: pairs with the producer's release store so the
                // header and payload published at `head` are fully visible.
                consumer_.cached_other = producer_.index.load(std::memory_order_acquire);
                if (head == consumer_.cached_other) {
                    return {};
                }
            }

            const std::size_t offset = head & mask_;
            const std::uint64_t header = load_header(offset);
            if (is_skip(header)) {
                const std::size_t skip = header_size(header);
                // release: skip bytes are finished; pairs with the producer's
                // acquire load of consumer_.index before those bytes are reused.
                consumer_.index.store(head + skip, std::memory_order_release);
                continue;
            }

            const std::size_t size = header_size(header);
            return {payload_at(offset + kHeaderSize), size};
        }
    }

    /// Releases the oldest message. Precondition: `front()` returned a message.
    /// Consumer thread only.
    void pop_front() noexcept {
        const std::size_t head = consumer_.index.load(std::memory_order_relaxed);
        const std::size_t size = header_size(load_header(head & mask_));
        // release: payload reads happen-before the producer reuses the record
        // (pairs with the producer's acquire load of consumer_.index).
        consumer_.index.store(head + record_bytes(size), std::memory_order_release);
    }

    /// Bytes currently occupied, including headers and skip padding. Exact
    /// only when called from the producer or consumer while the other side is
    /// idle.
    [[nodiscard]] std::size_t size_approx() const noexcept {
        // acquire/acquire: same snapshot rationale as SpscRing::size_approx.
        const std::size_t tail = producer_.index.load(std::memory_order_acquire);
        const std::size_t head = consumer_.index.load(std::memory_order_acquire);
        return tail - head;
    }

    [[nodiscard]] bool empty_approx() const noexcept { return size_approx() == 0; }
    [[nodiscard]] std::size_t capacity() const noexcept { return capacity_; }

    /// Largest payload that is guaranteed to fit in an empty ring at any
    /// aligned read/write offset, accounting for the header, 8-byte alignment
    /// and wrap padding. `try_reserve` of a larger size always fails.
    [[nodiscard]] std::size_t max_message_size() const noexcept { return max_message_size_; }

private:
    static constexpr std::size_t kAlign = 8;
    static constexpr std::size_t kHeaderSize = 8;
    static constexpr std::uint64_t kSkipFlag = std::uint64_t{1} << 63U;
    static constexpr std::uint64_t kSizeMask = ~kSkipFlag;

    [[nodiscard]] static std::size_t validated(std::size_t capacity_bytes) {
        if (capacity_bytes == 0) {
            throw std::invalid_argument("SpscByteRing capacity must be > 0");
        }
        return std::max(detail::round_up_pow2(capacity_bytes), kAlign);
    }

    [[nodiscard]] static constexpr std::size_t align_up(std::size_t value) noexcept {
        return (value + (kAlign - 1)) & ~(kAlign - 1);
    }

    [[nodiscard]] static constexpr std::size_t record_bytes(std::size_t payload) noexcept {
        return kHeaderSize + align_up(payload);
    }

    /// Empty-ring worst case: a record of size R may need skip padding of
    /// R - kAlign plus the record itself, so 2R - kAlign <= capacity.
    [[nodiscard]] static constexpr std::size_t compute_max_message_size(
        std::size_t capacity) noexcept {
        const std::size_t max_record = ((capacity + kAlign) / 2) & ~(kAlign - 1);
        return max_record < kHeaderSize ? 0 : max_record - kHeaderSize;
    }

    [[nodiscard]] static constexpr std::uint64_t message_header(std::size_t size) noexcept {
        return static_cast<std::uint64_t>(size);
    }

    [[nodiscard]] static constexpr std::uint64_t skip_header(std::size_t skip) noexcept {
        return kSkipFlag | static_cast<std::uint64_t>(skip);
    }

    [[nodiscard]] static constexpr bool is_skip(std::uint64_t header) noexcept {
        return (header & kSkipFlag) != 0;
    }

    [[nodiscard]] static constexpr std::size_t header_size(std::uint64_t header) noexcept {
        return static_cast<std::size_t>(header & kSizeMask);
    }

    [[nodiscard]] bool fits(std::size_t tail, std::size_t head, std::size_t size, std::size_t& skip,
                            std::size_t& payload_offset) const noexcept {
        const std::size_t record = record_bytes(size);
        const std::size_t free = capacity_ - (tail - head);
        const std::size_t offset = tail & mask_;
        const std::size_t remaining = capacity_ - offset;
        skip = 0;
        std::size_t need = record;
        if (remaining < record) {
            skip = remaining;
            need = skip + record;
        }
        if (need > free) {
            return false;
        }
        payload_offset = (skip == 0 ? offset : 0) + kHeaderSize;
        return true;
    }

    void store_header(std::size_t offset, std::uint64_t header) noexcept {
        std::memcpy(&words_[offset / kAlign], &header, sizeof(header));
    }

    [[nodiscard]] std::uint64_t load_header(std::size_t offset) const noexcept {
        std::uint64_t header = 0;
        std::memcpy(&header, &words_[offset / kAlign], sizeof(header));
        return header;
    }

    /// Byte view of an 8-byte-aligned offset. A zero-length payload that
    /// starts at `capacity_` is reported as offset 0 so the pointer stays
    /// inside the allocation. reinterpret_cast hands out the payload view.
    [[nodiscard]] std::byte* payload_at(std::size_t offset) noexcept {
        const std::size_t wrapped = offset & mask_;
        return reinterpret_cast<std::byte*>(&words_[wrapped / kAlign]);  // NOLINT(cppcoreguidelines-pro-type-reinterpret-cast)
    }

    [[nodiscard]] const std::byte* payload_at(std::size_t offset) const noexcept {
        const std::size_t wrapped = offset & mask_;
        return reinterpret_cast<const std::byte*>(&words_[wrapped / kAlign]);  // NOLINT(cppcoreguidelines-pro-type-reinterpret-cast)
    }

    /// Producer state: published byte index, cached consumer index, and the
    /// in-flight reservation (private to the producer thread).
    struct alignas(kCacheLineSize) Producer {
        std::atomic<std::size_t> index{0};
        std::size_t cached_other{0};
        std::size_t reserved_size{0};
        std::size_t reserved_skip{0};
        std::size_t reserved_tail{0};
        bool reserved{false};
    };

    /// Consumer state: published byte index and a cache of the producer index.
    struct alignas(kCacheLineSize) Consumer {
        std::atomic<std::size_t> index{0};
        std::size_t cached_other{0};
    };

    const std::size_t capacity_;
    const std::size_t mask_;
    const std::size_t max_message_size_;
    std::vector<std::uint64_t> words_;
    Producer producer_;
    Consumer consumer_;
};

}  // namespace lfc

#if defined(_MSC_VER)
#pragma warning(pop)
#endif
