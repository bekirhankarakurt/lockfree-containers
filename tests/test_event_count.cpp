// SPDX-License-Identifier: MIT
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <stdexcept>
#include <thread>
#include <vector>

#include "lfc/event_count.hpp"
#include "lfc/mpmc_queue.hpp"
#include "lfc/spsc_ring.hpp"
#include "test_framework.hpp"
#include "test_support.hpp"

using lfc::EventCount;
using Clock = std::chrono::steady_clock;
using std::chrono::milliseconds;
using std::chrono::seconds;

namespace {

// Far above any scheduling delay: reaching it means a wake-up was lost.
constexpr seconds kLostWakeup{60};

void yield_until_waiting(const EventCount& event, std::uint64_t waiters) {
    while (event.waiters_approx() != waiters) {
        std::this_thread::yield();
    }
}

}  // namespace

TEST_CASE("event count: a true predicate returns at once and runs once") {
    EventCount event;
    int calls = 0;
    event.await([&] {
        ++calls;
        CHECK(event.waiters_approx() == 0);  // fast path does not register
        return true;
    });
    CHECK(calls == 1);
    CHECK(event.await_for(seconds(0), [] { return true; }));
}

TEST_CASE("event count: notification between the re-check and the sleep is not lost") {
    EventCount event;
    int calls = 0;
    const auto start = Clock::now();
    // The second call runs after registration. Notifying from inside it and
    // still returning false reproduces the classic lost wake-up window.
    const bool ready = event.await_for(kLostWakeup, [&] {
        ++calls;
        if (calls == 2) {
            CHECK(event.waiters_approx() == 1);
            event.notify_all();
        }
        return calls > 2;
    });
    CHECK(ready);
    CHECK(calls == 3);
    CHECK(Clock::now() - start < kLostWakeup / 2);
    CHECK(event.waiters_approx() == 0);
}

TEST_CASE("event count: a throwing predicate deregisters the waiter") {
    EventCount event;
    int calls = 0;
    const auto throw_when_registered = [&]() -> bool {
        ++calls;
        if (calls == 2) {
            throw std::runtime_error("predicate");
        }
        return false;
    };
    CHECK_THROWS_AS(event.await(throw_when_registered), std::runtime_error);
    CHECK(calls == 2);
    CHECK(event.waiters_approx() == 0);
}

TEST_CASE("event count: timeout") {
    EventCount event;
    const auto start = Clock::now();
    CHECK(!event.await_for(milliseconds(20), [] { return false; }));
    CHECK(Clock::now() - start >= milliseconds(20));
    CHECK(!event.await_for(seconds(0), [] { return false; }));
    CHECK(!event.await_for(std::chrono::nanoseconds::min(), [] { return false; }));
    CHECK(event.waiters_approx() == 0);

    // A condition that became true without a notification is still reported.
    int calls = 0;
    CHECK(event.await_for(milliseconds(1), [&] { return ++calls == 3; }));
}

TEST_CASE("event count: unrelated notifications do not postpone the timeout") {
    EventCount event;
    const auto start = Clock::now();
    // Every evaluation changes the epoch, so the waiter never gets to sleep.
    CHECK(!event.await_for(milliseconds(20), [&] {
        event.notify_all();
        return false;
    }));
    CHECK(Clock::now() - start >= milliseconds(20));
}

TEST_CASE("event count: the largest timeout does not overflow") {
    EventCount event;
    std::atomic<bool> flag{false};
    std::atomic<bool> result{false};
    std::thread waiter([&] {
        result = event.await_for(std::chrono::nanoseconds::max(),
                                 [&] { return flag.load(std::memory_order_relaxed); });
    });
    yield_until_waiting(event, 1);
    // relaxed: visibility must come from the event count itself.
    flag.store(true, std::memory_order_relaxed);
    event.notify_all();
    waiter.join();
    CHECK(result);
}

TEST_CASE("event count: notify_all wakes every waiter and publishes plain data") {
    constexpr std::size_t kWaiters = 4;
    EventCount event;
    // Not atomic, and no flag guards it: only the event count orders the write
    // before the reads, so TSan reports a race if its orderings are too weak.
    int payload = 0;
    std::vector<std::thread> threads;
    threads.reserve(kWaiters);
    for (std::size_t i = 0; i < kWaiters; ++i) {
        threads.emplace_back([&] {
            // Calls 1 and 2 run before sleeping; call 3 needs a new epoch.
            int calls = 0;
            event.await([&] { return ++calls == 3; });
            CHECK(payload == 42);
        });
    }
    yield_until_waiting(event, kWaiters);
    payload = 42;
    event.notify_all();
    for (auto& thread : threads) {
        thread.join();
    }
    CHECK(event.waiters_approx() == 0);
}

TEST_CASE("event count: blocking SPSC transfer keeps order without lost wake-ups") {
    const std::size_t count = lfc_test::scaled(200000);
    lfc::SpscRing<std::size_t> ring(2);  // tiny: both sides block often
    EventCount not_empty;
    EventCount not_full;
    std::atomic<bool> in_order{true};
    std::thread consumer([&] {
        for (std::size_t expected = 0; expected < count; ++expected) {
            std::size_t value = 0;
            const bool woken = not_empty.await_for(kLostWakeup, [&] { return ring.try_pop(value); });
            CHECK(woken);
            if (!woken) {
                return;
            }
            not_full.notify_all();
            if (value != expected) {
                in_order = false;
            }
        }
    });
    for (std::size_t i = 0; i < count; ++i) {
        const bool woken = not_full.await_for(kLostWakeup, [&] { return ring.try_push(i); });
        CHECK(woken);
        if (!woken) {
            break;
        }
        not_empty.notify_all();
    }
    consumer.join();
    CHECK(in_order);
    CHECK(ring.try_pop() == std::nullopt);
}

TEST_CASE("event count: blocking MPMC transfer is exactly-once and shuts down") {
    constexpr std::size_t kThreads = 3;
    const std::size_t per_producer = lfc_test::scaled(50000);
    lfc::MpmcQueue<std::size_t> queue(4);
    EventCount not_empty;
    EventCount not_full;
    std::atomic<bool> closed{false};
    std::vector<std::atomic<int>> seen(kThreads * per_producer);
    std::vector<std::thread> producers;
    std::vector<std::thread> consumers;
    producers.reserve(kThreads);
    consumers.reserve(kThreads);
    for (std::size_t p = 0; p < kThreads; ++p) {
        producers.emplace_back([&, p] {
            for (std::size_t i = 0; i < per_producer; ++i) {
                const std::size_t value = p * per_producer + i;
                const bool woken = not_full.await_for(kLostWakeup, [&] { return queue.try_push(value); });
                CHECK(woken);
                if (!woken) {
                    return;
                }
                not_empty.notify_all();
            }
        });
        consumers.emplace_back([&] {
            for (;;) {
                std::size_t value = 0;
                bool popped = false;
                const bool woken = not_empty.await_for(kLostWakeup, [&] {
                    // Read `closed` first: if it is set, every push is visible
                    // and a failed pop really means the queue is drained.
                    const bool stop = closed.load(std::memory_order_acquire);
                    popped = queue.try_pop(value);
                    return popped || stop;
                });
                CHECK(woken);
                if (!popped) {
                    return;
                }
                not_full.notify_all();
                seen[value].fetch_add(1, std::memory_order_relaxed);
            }
        });
    }
    for (auto& thread : producers) {
        thread.join();
    }
    closed.store(true, std::memory_order_release);
    not_empty.notify_all();
    for (auto& thread : consumers) {
        thread.join();
    }
    bool exactly_once = true;
    for (const auto& hits : seen) {
        exactly_once = exactly_once && hits.load(std::memory_order_relaxed) == 1;
    }
    CHECK(exactly_once);
}

LFC_TEST_MAIN()
