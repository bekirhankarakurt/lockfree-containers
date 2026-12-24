// SPDX-License-Identifier: MIT
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <numeric>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "lfc/spsc_ring.hpp"
#include "test_framework.hpp"
#include "test_support.hpp"

using lfc::SpscRing;
using lfc_test::MoveOnly;
using lfc_test::Tracked;

namespace {

constexpr int kPoison = -1;

/// Construction from kPoison throws after the live count was incremented.
struct ThrowingTracked : Tracked {
    explicit ThrowingTracked(int v) : Tracked(v) {
        if (v == kPoison) {
            throw std::runtime_error("poisoned element");
        }
    }
};

/// Assignment from a kPoison element throws while `armed`.
struct ThrowingSink {
    static bool& armed() {
        static bool value = true;
        return value;
    }

    ThrowingSink& operator=(const Tracked& source) {
        if (armed() && source.value == kPoison) {
            throw std::runtime_error("poisoned element");
        }
        value = source.value;
        return *this;
    }

    int value = 0;
};

template <typename It>
[[nodiscard]] It advanced(It it, std::size_t n) {
    return std::next(it, static_cast<std::ptrdiff_t>(n));
}

}  // namespace

TEST_CASE("spsc: capacity rounds up to power of two") {
    const SpscRing<int> a(1);
    const SpscRing<int> b(5);
    const SpscRing<int> c(64);
    CHECK(a.capacity() == 1);
    CHECK(b.capacity() == 8);
    CHECK(c.capacity() == 64);
    CHECK_THROWS_AS(SpscRing<int>(0), std::invalid_argument);
}

TEST_CASE("spsc: fifo order, full and empty") {
    SpscRing<int> ring(4);
    CHECK(ring.empty_approx());
    for (int i = 0; i < 4; ++i) {
        CHECK(ring.try_push(i));
    }
    CHECK(!ring.try_push(99));
    CHECK(ring.size_approx() == 4);
    for (int i = 0; i < 4; ++i) {
        int out = -1;
        CHECK(ring.try_pop(out));
        CHECK(out == i);
    }
    int out = -1;
    CHECK(!ring.try_pop(out));
    CHECK(!ring.try_pop().has_value());
}

TEST_CASE("spsc: wrap-around over many laps") {
    SpscRing<std::uint32_t> ring(8);
    std::uint32_t next_pop = 0;
    for (std::uint32_t i = 0; i < 1000; ++i) {
        REQUIRE(ring.try_push(i));
        if (i % 3 == 2) {
            while (auto v = ring.try_pop()) {
                CHECK(*v == next_pop);
                ++next_pop;
            }
        }
    }
    while (auto v = ring.try_pop()) {
        CHECK(*v == next_pop);
        ++next_pop;
    }
    CHECK(next_pop == 1000);
}

TEST_CASE("spsc: front/pop_front peek interface") {
    SpscRing<std::string> ring(2);
    CHECK(ring.front() == nullptr);
    CHECK(ring.try_emplace(3U, 'x'));
    const std::string* const head = ring.front();
    REQUIRE(head != nullptr);
    CHECK(*head == "xxx");
    ring.pop_front();
    CHECK(ring.front() == nullptr);
}

TEST_CASE("spsc: move-only types and failed push keeps value") {
    SpscRing<MoveOnly> ring(1);
    CHECK(ring.try_push(MoveOnly{1}));
    MoveOnly second{2};
    CHECK(!ring.try_push(std::move(second)));
    // A rejected push must not consume its argument.
    // cppcheck-suppress accessMoved
    CHECK(second.value == 2);  // NOLINT(bugprone-use-after-move)
    auto out = ring.try_pop();
    REQUIRE(out.has_value());
    CHECK(out->value == 1);
}

TEST_CASE("spsc: destructor destroys remaining elements") {
    {
        SpscRing<Tracked> ring(8);
        for (int i = 0; i < 5; ++i) {
            CHECK(ring.try_emplace(i));
        }
        CHECK(ring.try_pop().has_value());
        CHECK(Tracked::live().load() == 4);
    }
    CHECK(Tracked::live().load() == 0);
}

TEST_CASE("spsc: batch push and pop report partial success") {
    SpscRing<int> ring(4);
    const std::vector<int> in{0, 1, 2, 3, 4, 5};
    std::vector<int> out;

    // Empty ring and zero counts move nothing.
    CHECK(ring.try_pop_n(std::back_inserter(out), 3) == 0);
    CHECK(ring.try_push_n(in.begin(), 0) == 0);
    CHECK(ring.empty_approx());

    CHECK(ring.try_push_n(in.begin(), 3) == 3);
    CHECK(ring.try_pop_n(std::back_inserter(out), 0) == 0);
    CHECK(ring.size_approx() == 3);

    // One slot left: only the first of the remaining three fits.
    CHECK(ring.try_push_n(advanced(in.begin(), 3), 3) == 1);
    CHECK(ring.try_push_n(advanced(in.begin(), 4), 2) == 0);
    CHECK(ring.size_approx() == 4);

    CHECK(ring.try_pop_n(std::back_inserter(out), 1) == 1);
    CHECK(ring.try_pop_n(std::back_inserter(out), 100) == 3);
    CHECK((out == std::vector<int>{0, 1, 2, 3}));
    CHECK(ring.empty_approx());
}

TEST_CASE("spsc: batches wrap around and mix with single operations") {
    SpscRing<int> ring(8);
    std::vector<int> in(5);
    int next_in = 0;
    int next_out = 0;
    // 5 is coprime with 8, so batches start at every slot offset.
    for (int lap = 0; lap < 100; ++lap) {
        std::iota(in.begin(), in.end(), next_in);
        next_in += 5;
        REQUIRE(ring.try_push_n(in.begin(), in.size()) == in.size());
        REQUIRE(ring.try_push(next_in));
        ++next_in;

        int single = -1;
        REQUIRE(ring.try_pop(single));
        CHECK(single == next_out);
        ++next_out;
        std::vector<int> expected(5);
        std::iota(expected.begin(), expected.end(), next_out);
        next_out += 5;
        std::vector<int> out(5);
        REQUIRE(ring.try_pop_n(out.begin(), out.size()) == out.size());
        CHECK(out == expected);
    }
    CHECK(ring.empty_approx());
}

TEST_CASE("spsc: batch operations support move-only types") {
    SpscRing<MoveOnly> ring(2);
    std::vector<MoveOnly> in;
    for (int i = 1; i <= 3; ++i) {
        in.emplace_back(i);
    }
    CHECK(ring.try_push_n(std::make_move_iterator(in.begin()), in.size()) == 2);
    CHECK(in[0].value == -1);
    CHECK(in[1].value == -1);
    CHECK(in[2].value == 3);  // did not fit, so it must not be consumed

    std::vector<MoveOnly> out(2);
    CHECK(ring.try_pop_n(out.begin(), 2) == 2);
    CHECK(out[0].value == 1);
    CHECK(out[1].value == 2);
}

TEST_CASE("spsc: batch noexcept follows the element and iterator") {
    using IntRing = SpscRing<int>;
    using ThrowingRing = SpscRing<ThrowingTracked>;
    static_assert(noexcept(std::declval<IntRing&>().try_push_n(std::declval<const int*>(), 1)));
    static_assert(noexcept(std::declval<IntRing&>().try_pop_n(std::declval<int*>(), 1)));
    static_assert(!noexcept(std::declval<ThrowingRing&>().try_push_n(std::declval<const int*>(), 1)));
    static_assert(!noexcept(std::declval<ThrowingRing&>().try_pop_n(std::declval<ThrowingSink*>(), 1)));
}

TEST_CASE("spsc: batch push keeps the prefix when construction throws") {
    {
        SpscRing<ThrowingTracked> ring(4);
        // Offset the indices so the failing batch also wraps around.
        CHECK(ring.try_emplace(0));
        CHECK(ring.try_emplace(0));
        CHECK(ring.try_pop().has_value());
        CHECK(ring.try_pop().has_value());

        const std::vector<int> in{1, 2, 3, kPoison};
        CHECK_THROWS_AS((void)ring.try_push_n(in.begin(), in.size()), std::runtime_error);
        CHECK(ring.size_approx() == 3);
        CHECK(Tracked::live().load() == 3);

        // The failed slot is still usable.
        CHECK(ring.try_emplace(4));
        CHECK(!ring.try_emplace(5));
        for (int i = 1; i <= 4; ++i) {
            const auto value = ring.try_pop();
            REQUIRE(value.has_value());
            CHECK(value->value == i);
        }

        // Failure on the very first element publishes nothing.
        const std::vector<int> bad{kPoison, 1};
        CHECK_THROWS_AS((void)ring.try_push_n(bad.begin(), bad.size()), std::runtime_error);
        CHECK(ring.empty_approx());

        // Leave a partially pushed batch for the destructor.
        CHECK_THROWS_AS((void)ring.try_push_n(in.begin(), in.size()), std::runtime_error);
    }
    CHECK(Tracked::live().load() == 0);
}

TEST_CASE("spsc: batch pop keeps the failing element when assignment throws") {
    {
        SpscRing<Tracked> ring(4);
        CHECK(ring.try_emplace(1));
        CHECK(ring.try_emplace(2));
        CHECK(ring.try_emplace(kPoison));
        CHECK(ring.try_emplace(4));

        std::vector<ThrowingSink> out(4);
        ThrowingSink::armed() = true;
        CHECK_THROWS_AS((void)ring.try_pop_n(out.begin(), out.size()), std::runtime_error);
        CHECK(out[0].value == 1);
        CHECK(out[1].value == 2);
        CHECK(ring.size_approx() == 2);
        CHECK(Tracked::live().load() == 2);

        ThrowingSink::armed() = false;
        CHECK(ring.try_pop_n(out.begin(), out.size()) == 2);
        CHECK(out[0].value == kPoison);
        CHECK(out[1].value == 4);
        CHECK(Tracked::live().load() == 0);
    }
    CHECK(Tracked::live().load() == 0);
}

TEST_CASE("spsc: concurrent batches of varying size preserve order") {
    const std::uint64_t count = lfc_test::scaled(2'000'000);
    SpscRing<std::uint64_t> ring(64);
    std::thread producer([&] {
        std::vector<std::uint64_t> batch(97);  // larger than the ring: forces partial pushes
        std::uint64_t next = 0;
        std::size_t size = 1;
        while (next < count) {
            std::iota(batch.begin(), batch.end(), next);
            const auto wanted = static_cast<std::size_t>(std::min<std::uint64_t>(size, count - next));
            const std::size_t pushed = ring.try_push_n(batch.begin(), wanted);
            if (pushed == 0) {
                std::this_thread::yield();
            }
            next += pushed;
            size = size % batch.size() + 1;
        }
    });
    std::vector<std::uint64_t> out(41);
    std::vector<std::uint64_t> expected(out.size());
    std::uint64_t received = 0;
    std::size_t size = 1;
    bool ordered = true;
    while (received < count) {
        const std::size_t popped = ring.try_pop_n(out.begin(), size);
        if (popped == 0) {
            std::this_thread::yield();
        }
        std::iota(expected.begin(), expected.end(), received);
        ordered = ordered && std::equal(out.begin(), advanced(out.begin(), popped), expected.begin());
        received += popped;
        size = size % out.size() + 1;
    }
    producer.join();
    CHECK(ordered);
    CHECK(received == count);
    CHECK(ring.empty_approx());
}

TEST_CASE("spsc: concurrent stress preserves order and content") {
    const std::uint64_t count = lfc_test::scaled(2'000'000);
    SpscRing<std::uint64_t> ring(1024);
    std::thread producer([&] {
        for (std::uint64_t i = 0; i < count; ++i) {
            while (!ring.try_push(i)) {
                std::this_thread::yield();
            }
        }
    });
    std::uint64_t expected = 0;
    bool ordered = true;
    while (expected < count) {
        std::uint64_t value = 0;
        if (ring.try_pop(value)) {
            ordered = ordered && value == expected;
            ++expected;
        } else {
            std::this_thread::yield();
        }
    }
    producer.join();
    CHECK(ordered);
    CHECK(ring.empty_approx());
}

LFC_TEST_MAIN()
