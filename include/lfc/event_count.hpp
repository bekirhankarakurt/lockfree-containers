// SPDX-License-Identifier: MIT
/// @file event_count.hpp
/// @brief Optional blocking waits on top of the non-blocking containers.
#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>

#include "lfc/config.hpp"

#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4324)  // padding from alignas is intentional
#endif

namespace lfc {

/// Lets threads sleep until a lock-free operation may succeed, without adding
/// a lock to the operation itself. Works with any container or flag:
///
/// @code
/// // consumer                                  // producer
/// not_empty.await([&] {                        if (ring.try_push(v)) {
///     return ring.try_pop(v);                      not_empty.notify_all();
/// });                                          }
/// @endcode
///
/// The notifier makes the condition true first and calls notify_all() second.
/// The waiter registers itself first and re-checks the condition second. Both
/// steps meet in read-modify-write operations on one atomic word, so either the
/// notifier sees the waiter or the waiter sees the new state: no lost wake-up.
///
/// notify_all() is a single atomic RMW while nobody waits. With a registered
/// waiter it also takes a mutex and signals a condition variable, so a hard
/// real-time thread that must stay wait-free should keep to the `try_*` calls.
///
/// There is deliberately no `notify_one`: a thread woken by it can find its
/// condition still false (MpmcQueue::try_pop fails while an *earlier* producer
/// is unfinished), which would use up the only wake-up meant for that element.
///
/// The object must outlive every call on it, including a notify_all() that is
/// still running after the waiter it released has returned.
class EventCount {
public:
    EventCount() = default;
    EventCount(const EventCount&) = delete;
    EventCount& operator=(const EventCount&) = delete;
    EventCount(EventCount&&) = delete;
    EventCount& operator=(EventCount&&) = delete;
    ~EventCount() = default;

    /// Wakes every waiter so that it re-evaluates its predicate. Call it after
    /// the change that can make a predicate true. Any thread.
    void notify_all() {
        // release: pairs with the acquire RMW in Registration and the acquire
        // load in epoch_changed(); state written before this call is visible to
        // a waiter that observes the new epoch. The waiter count needs no
        // acquire: an RMW always reads the latest value of `state_`.
        const std::uint64_t previous = state_.fetch_add(kEpochStep, std::memory_order_release);
        if ((previous & kWaiterMask) == 0) {
            return;
        }
        {
            // A waiter holds the mutex from its epoch check until it sleeps.
            // Passing through the mutex keeps the signal out of that gap.
            const std::lock_guard<std::mutex> lock(mutex_);
        }
        wakeup_.notify_all();
    }

    /// Blocks until @p ready returns true. The predicate may have side effects
    /// (typically a `try_pop`); it runs on the calling thread, with no lock
    /// held, and is not called again after it returns true. Exceptions from it
    /// propagate.
    template <typename Predicate>
    void await(Predicate ready) {
        (void)wait_loop(ready, [this](std::uint64_t epoch) {
            std::unique_lock<std::mutex> lock(mutex_);
            wakeup_.wait(lock, [this, epoch] { return epoch_changed(epoch); });
            return true;
        });
    }

    /// Like await(), but gives up after @p timeout (steady clock). A zero or
    /// negative timeout does not sleep.
    /// @return the last result of @p ready, which is evaluated once more after
    ///         the deadline.
    template <typename Predicate>
    [[nodiscard]] bool await_for(std::chrono::nanoseconds timeout, Predicate ready) {
        using Clock = std::chrono::steady_clock;
        const Clock::time_point start = Clock::now();
        if (timeout > Clock::time_point::max() - start) {
            await(ready);  // the deadline is not representable: wait forever
            return true;
        }
        const Clock::time_point deadline =
            start + std::chrono::duration_cast<Clock::duration>(timeout);
        return wait_loop(ready, [this, deadline](std::uint64_t epoch) {
            std::unique_lock<std::mutex> lock(mutex_);
            // The clock is checked even after a notification; otherwise a
            // stream of unrelated notifications could postpone the timeout.
            return wakeup_.wait_until(lock, deadline,
                                      [this, epoch] { return epoch_changed(epoch); }) &&
                   Clock::now() < deadline;
        });
    }

    /// Number of registered waiters; may be stale by the time it returns.
    [[nodiscard]] std::uint64_t waiters_approx() const noexcept {
        // relaxed: a monitoring hint, no other data depends on it.
        return state_.load(std::memory_order_relaxed) & kWaiterMask;
    }

private:
    // state_ = {epoch:44 | waiters:20}. An epoch repeats only after 2^44
    // notifications while one waiter is stalled just before it sleeps.
    static constexpr std::uint64_t kEpochStep = std::uint64_t{1} << 20U;
    static constexpr std::uint64_t kWaiterMask = kEpochStep - 1;

    /// Counts the calling thread as a waiter for the lifetime of the object, so
    /// the count is also restored when the predicate throws.
    class Registration {
    public:
        explicit Registration(std::atomic<std::uint64_t>& state)
            : state_(state),
              // acquire: pairs with the release RMW in notify_all(). If that RMW
              // came first, this one reads from its release sequence and the
              // next predicate call sees the notifier's change. If it comes
              // later, it reads our registration and wakes us.
              epoch_(state.fetch_add(1, std::memory_order_acquire) & ~kWaiterMask) {}
        Registration(const Registration&) = delete;
        Registration& operator=(const Registration&) = delete;
        Registration(Registration&&) = delete;
        Registration& operator=(Registration&&) = delete;
        // relaxed: publishes nothing; a notifier that still counts us only
        // sends a superfluous signal.
        ~Registration() { state_.fetch_sub(1, std::memory_order_relaxed); }

        [[nodiscard]] std::uint64_t epoch() const noexcept { return epoch_; }

    private:
        std::atomic<std::uint64_t>& state_;
        std::uint64_t epoch_;
    };

    [[nodiscard]] bool epoch_changed(std::uint64_t epoch) const noexcept {
        // acquire: pairs with the release RMW in notify_all(), so the predicate
        // call that follows sees the state change behind the new epoch.
        return (state_.load(std::memory_order_acquire) & ~kWaiterMask) != epoch;
    }

    /// @p block sleeps until the epoch changes; it returns false on timeout.
    template <typename Predicate, typename Block>
    [[nodiscard]] bool wait_loop(Predicate& ready, Block block) {
        if (ready()) {
            return true;  // fast path: no shared write
        }
        for (;;) {
            const Registration waiter(state_);
            if (ready()) {
                return true;
            }
            if (!block(waiter.epoch())) {
                return ready();
            }
        }
    }

    // Notifiers write state_ on every call; keep it off the line that holds the
    // slow-path mutex and away from neighbouring objects.
    alignas(kCacheLineSize) std::atomic<std::uint64_t> state_{0};
    alignas(kCacheLineSize) std::mutex mutex_;
    std::condition_variable wakeup_;
};

}  // namespace lfc

#if defined(_MSC_VER)
#pragma warning(pop)
#endif
