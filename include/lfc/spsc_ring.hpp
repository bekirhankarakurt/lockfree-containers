// SPDX-License-Identifier: MIT
/// @file spsc_ring.hpp
/// @brief Wait-free single-producer / single-consumer bounded ring buffer.
#pragma once

#include <atomic>
#include <cstddef>
#include <iterator>
#include <vector>
#include <new>
#include <optional>
#include <stdexcept>
#include <type_traits>
#include <utility>

#include "lfc/config.hpp"

#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4324)  // padding from alignas is intentional
#endif

namespace lfc {

/// Bounded FIFO for exactly one producer thread and one consumer thread.
///
/// Both `try_push` and `try_pop` are wait-free: each completes in a bounded
/// number of steps with no CAS loops. The batch forms `try_push_n` and
/// `try_pop_n` are bounded by the requested count. The capacity is rounded up to a power of
/// two so that index wrap-around is a mask instead of a division.
///
/// Each side keeps a private cached copy of the other side's index, so the
/// shared cache line is only touched when the cached value says the ring is
/// full (producer) or empty (consumer).
template <typename T>
class SpscRing {
    static_assert(std::is_nothrow_destructible_v<T>, "T must be nothrow destructible");

public:
    using value_type = T;

    /// @param min_capacity Minimum number of elements; rounded up to a power of two.
    /// @throws std::invalid_argument if @p min_capacity is zero.
    explicit SpscRing(std::size_t min_capacity)
        : capacity_(validated(min_capacity)),
          mask_(capacity_ - 1),
          slots_(capacity_) {}

    SpscRing(const SpscRing&) = delete;
    SpscRing& operator=(const SpscRing&) = delete;
    SpscRing(SpscRing&&) = delete;
    SpscRing& operator=(SpscRing&&) = delete;

    ~SpscRing() {
        // No concurrent access is allowed during destruction.
        std::size_t head = consumer_.index.load(std::memory_order_relaxed);
        const std::size_t tail = producer_.index.load(std::memory_order_relaxed);
        for (; head != tail; ++head) {
            slots_[head & mask_].ptr()->~T();
        }
    }

    /// Constructs an element in place. Producer thread only.
    /// @return false if the ring is full (arguments are not consumed).
    template <typename... Args>
    [[nodiscard]] bool try_emplace(Args&&... args) noexcept(
        std::is_nothrow_constructible_v<T, Args&&...>) {
        const std::size_t tail = producer_.index.load(std::memory_order_relaxed);
        if (tail - producer_.cached_other == capacity_) {
            // acquire: pairs with the consumer's release store of its index, so
            // the consumer's move-out + destructor of that slot happen-before
            // we construct a new object in it.
            producer_.cached_other = consumer_.index.load(std::memory_order_acquire);
            if (tail - producer_.cached_other == capacity_) {
                return false;
            }
        }
        ::new (slots_[tail & mask_].raw()) T(std::forward<Args>(args)...);
        // release: publishes the constructed element; pairs with the consumer's
        // acquire load of producer_.index.
        producer_.index.store(tail + 1, std::memory_order_release);
        return true;
    }

    /// Copies @p value into the ring. Producer thread only.
    [[nodiscard]] bool try_push(const T& value) noexcept(std::is_nothrow_copy_constructible_v<T>) {
        return try_emplace(value);
    }

    /// Moves @p value into the ring. Producer thread only.
    /// @p value is left untouched when the ring is full.
    [[nodiscard]] bool try_push(T&& value) noexcept(std::is_nothrow_move_constructible_v<T>) {
        return try_emplace(std::move(value));
    }

    /// Constructs up to @p count elements from the range starting at @p first
    /// and publishes them with a single release store. Producer thread only.
    ///
    /// Pushes as many elements as fit, in order; only that many source elements
    /// are read. Wrap `first` in `std::make_move_iterator` to move instead of
    /// copy, which also supports move-only types.
    ///
    /// If constructing an element throws, the elements before it stay in the
    /// ring and are published, and the exception propagates: the same outcome as
    /// calling `try_push` in a loop. Nothing is leaked or destroyed twice.
    ///
    /// @tparam ForwardIt Multi-pass iterator, so the caller can resume after a
    ///         partial push from `std::next(first, returned)`.
    /// @return Number of elements pushed; less than @p count if the ring filled up.
    template <typename ForwardIt>
    [[nodiscard]] std::size_t try_push_n(ForwardIt first, std::size_t count) noexcept(
        std::is_nothrow_constructible_v<T, decltype(*first)> && noexcept(*first) &&
        noexcept(++std::declval<ForwardIt&>())) {
        static_assert(std::is_base_of_v<std::forward_iterator_tag,
                                        typename std::iterator_traits<ForwardIt>::iterator_category>,
                      "try_push_n needs a forward iterator to make partial pushes resumable");
        BatchCommit batch(producer_.index);
        std::size_t free_slots = capacity_ - (batch.next() - producer_.cached_other);
        if (free_slots < count) {
            // acquire: pairs with the consumer's release store of its index, so
            // every slot counted as free has already been destroyed.
            producer_.cached_other = consumer_.index.load(std::memory_order_acquire);
            free_slots = capacity_ - (batch.next() - producer_.cached_other);
        }
        const std::size_t pushed = count < free_slots ? count : free_slots;
        for (std::size_t i = 0; i < pushed; ++i) {
            ::new (slots_[batch.next() & mask_].raw()) T(*first);
            batch.advance();
            ++first;
        }
        return pushed;  // ~BatchCommit publishes the batch
    }

    /// Moves the oldest element into @p out. Consumer thread only.
    /// @return false if the ring is empty.
    [[nodiscard]] bool try_pop(T& out) noexcept(std::is_nothrow_move_assignable_v<T>) {
        T* const element = front();
        if (element == nullptr) {
            return false;
        }
        out = std::move(*element);
        pop_front();
        return true;
    }

    /// Removes and returns the oldest element. Consumer thread only.
    [[nodiscard]] std::optional<T> try_pop() noexcept(std::is_nothrow_move_constructible_v<T>) {
        T* const element = front();
        if (element == nullptr) {
            return std::nullopt;
        }
        std::optional<T> result{std::move(*element)};
        pop_front();
        return result;
    }

    /// Moves up to @p max_count of the oldest elements to @p out, in FIFO order,
    /// and frees their slots with a single release store. Consumer thread only.
    ///
    /// If writing an element to @p out throws, the elements before it have been
    /// popped, that element stays at the front of the ring (in whatever state
    /// the failed move left it), and the exception propagates: the same outcome
    /// as calling `try_pop(T&)` in a loop.
    ///
    /// @tparam OutputIt Output iterator accepting `T&&`, e.g. a container
    ///         iterator or `std::back_inserter`.
    /// @return Number of elements popped; less than @p max_count if the ring ran empty.
    template <typename OutputIt>
    [[nodiscard]] std::size_t try_pop_n(OutputIt out, std::size_t max_count) noexcept(
        noexcept(*out = std::declval<T&&>()) && noexcept(++std::declval<OutputIt&>())) {
        BatchCommit batch(consumer_.index);
        std::size_t available = consumer_.cached_other - batch.next();
        if (available < max_count) {
            // acquire: pairs with the producer's release store, so every element
            // counted as available is fully visible.
            consumer_.cached_other = producer_.index.load(std::memory_order_acquire);
            available = consumer_.cached_other - batch.next();
        }
        const std::size_t popped = max_count < available ? max_count : available;
        for (std::size_t i = 0; i < popped; ++i) {
            T* const element = slots_[batch.next() & mask_].ptr();
            *out = std::move(*element);
            element->~T();
            batch.advance();
            ++out;
        }
        return popped;  // ~BatchCommit hands the slots back
    }

    /// Returns a pointer to the oldest element, or nullptr if empty.
    /// The element stays in the ring until `pop_front()`. Consumer thread only.
    [[nodiscard]] T* front() noexcept {
        const std::size_t head = consumer_.index.load(std::memory_order_relaxed);
        if (head == consumer_.cached_other) {
            // acquire: pairs with the producer's release store so the element
            // constructed in slot `head` is fully visible.
            consumer_.cached_other = producer_.index.load(std::memory_order_acquire);
            if (head == consumer_.cached_other) {
                return nullptr;
            }
        }
        return slots_[head & mask_].ptr();
    }

    /// Destroys the oldest element. Precondition: `front() != nullptr`.
    /// Consumer thread only.
    void pop_front() noexcept {
        const std::size_t head = consumer_.index.load(std::memory_order_relaxed);
        slots_[head & mask_].ptr()->~T();
        // release: our reads of the slot and its destruction happen-before the
        // producer reuses it (pairs with the producer's acquire load).
        consumer_.index.store(head + 1, std::memory_order_release);
    }

    /// Number of elements; exact only when called from the producer or consumer
    /// while the other side is idle.
    [[nodiscard]] std::size_t size_approx() const noexcept {
        const std::size_t tail = producer_.index.load(std::memory_order_acquire);
        const std::size_t head = consumer_.index.load(std::memory_order_acquire);
        return tail - head;  // unsigned wrap-around keeps this correct
    }

    [[nodiscard]] bool empty_approx() const noexcept { return size_approx() == 0; }
    [[nodiscard]] std::size_t capacity() const noexcept { return capacity_; }

private:
    [[nodiscard]] static std::size_t validated(std::size_t min_capacity) {
        if (min_capacity == 0) {
            throw std::invalid_argument("SpscRing capacity must be > 0");
        }
        return detail::round_up_pow2(min_capacity);
    }

    /// One side's state: its own index (shared) and a cache of the other side's
    /// index (private). Aligned to keep producer and consumer on separate lines.
    struct alignas(kCacheLineSize) Side {
        std::atomic<std::size_t> index{0};
        std::size_t cached_other{0};
    };

    /// Tracks how far a batch has progressed and stores the index once on scope
    /// exit. Doing it in the destructor keeps the index in step with element
    /// lifetimes when a user-supplied operation throws mid-batch.
    class BatchCommit {
    public:
        explicit BatchCommit(std::atomic<std::size_t>& index) noexcept
            : index_(index), start_(index.load(std::memory_order_relaxed)), next_(start_) {}

        BatchCommit(const BatchCommit&) = delete;
        BatchCommit& operator=(const BatchCommit&) = delete;
        BatchCommit(BatchCommit&&) = delete;
        BatchCommit& operator=(BatchCommit&&) = delete;

        ~BatchCommit() {
            if (next_ != start_) {
                // release: publishes every slot touched by the batch; pairs with
                // the opposite side's acquire load of this index.
                index_.store(next_, std::memory_order_release);
            }
        }

        [[nodiscard]] std::size_t next() const noexcept { return next_; }
        void advance() noexcept { ++next_; }

    private:
        std::atomic<std::size_t>& index_;
        const std::size_t start_;
        std::size_t next_;
    };

    const std::size_t capacity_;
    const std::size_t mask_;
    std::vector<detail::RawStorage<T>> slots_;
    Side producer_;
    Side consumer_;
};

}  // namespace lfc

#if defined(_MSC_VER)
#pragma warning(pop)
#endif
