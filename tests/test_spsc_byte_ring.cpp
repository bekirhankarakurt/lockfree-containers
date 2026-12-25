// SPDX-License-Identifier: MIT
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <thread>
#include <vector>

#include "lfc/spsc_byte_ring.hpp"
#include "test_framework.hpp"
#include "test_support.hpp"

using lfc::SpscByteRing;

namespace {

[[nodiscard]] bool aligned8(const void* pointer) {
    return (reinterpret_cast<std::uintptr_t>(pointer) & 7U) == 0;  // NOLINT(cppcoreguidelines-pro-type-reinterpret-cast)
}

void fill_pattern(std::byte* data, std::size_t size, std::uint64_t sequence) {
    for (std::size_t i = 0; i < size; ++i) {
        // Subscript on the reserved payload is the producer fill path under test.
        data[i] = static_cast<std::byte>((sequence + i) & 0xFFU);  // NOLINT(cppcoreguidelines-pro-bounds-pointer-arithmetic)
    }
}

[[nodiscard]] bool matches_pattern(const std::byte* data, std::size_t size, std::uint64_t sequence) {
    for (std::size_t i = 0; i < size; ++i) {
        if (data[i] != static_cast<std::byte>((sequence + i) & 0xFFU)) {  // NOLINT(cppcoreguidelines-pro-bounds-pointer-arithmetic)
            return false;
        }
    }
    return true;
}

/// Advances an empty ring so the next write starts at @p offset.
void seek_empty(SpscByteRing& ring, std::size_t offset) {
    std::size_t advanced = 0;
    while (advanced < offset) {
        CHECK(ring.try_push(nullptr, 0));
        const auto message = ring.front();
        CHECK(static_cast<bool>(message));
        CHECK(message.size == 0);
        ring.pop_front();
        advanced += 8;
    }
    CHECK(ring.empty_approx());
}

class Lcg {
public:
    explicit Lcg(std::uint32_t seed) : state_(seed) {}

    [[nodiscard]] std::uint32_t next() noexcept {
        state_ = state_ * 1664525U + 1013904223U;
        return state_;
    }

private:
    std::uint32_t state_;
};

}  // namespace

TEST_CASE("spsc_byte: capacity rounds up to power of two") {
    const SpscByteRing a(1);
    const SpscByteRing b(5);
    const SpscByteRing c(64);
    CHECK(a.capacity() == 8);
    CHECK(b.capacity() == 8);
    CHECK(c.capacity() == 64);
    // cppcheck-suppress unusedScopedObject
    CHECK_THROWS_AS(SpscByteRing(0), std::invalid_argument);
}

TEST_CASE("spsc_byte: empty, full, and fifo order") {
    SpscByteRing ring(64);
    CHECK(ring.empty_approx());
    CHECK(!ring.front());

    const std::array<std::uint8_t, 3> first{1, 2, 3};
    const std::array<std::uint8_t, 2> second{4, 5};
    CHECK(ring.try_push(first.data(), first.size()));
    CHECK(ring.try_push(second.data(), second.size()));
    CHECK(ring.size_approx() > 0);

    auto message = ring.front();
    REQUIRE(message);
    CHECK(message.size == first.size());
    CHECK(std::memcmp(message.data, first.data(), first.size()) == 0);
    ring.pop_front();

    message = ring.front();
    REQUIRE(message);
    CHECK(message.size == second.size());
    CHECK(std::memcmp(message.data, second.data(), second.size()) == 0);
    ring.pop_front();
    CHECK(!ring.front());
    CHECK(ring.empty_approx());

    std::vector<std::uint8_t> payload(ring.max_message_size(), 0xAB);
    std::size_t pushed = 0;
    while (ring.try_push(payload.data(), payload.size())) {
        ++pushed;
    }
    CHECK(pushed > 0);
    CHECK(!ring.try_push(payload.data(), payload.size()));
    CHECK(!ring.try_reserve(1));
    for (std::size_t i = 0; i < pushed; ++i) {
        message = ring.front();
        REQUIRE(message);
        CHECK(message.size == payload.size());
        ring.pop_front();
    }
    CHECK(!ring.front());
}

TEST_CASE("spsc_byte: zero-length message is distinct from empty") {
    SpscByteRing ring(32);
    CHECK(!ring.front());

    const auto reserved = ring.try_reserve(0);
    REQUIRE(reserved);
    CHECK(reserved.size == 0);
    CHECK(reserved.data != nullptr);
    ring.commit(0);

    const auto message = ring.front();
    REQUIRE(message);
    CHECK(message.size == 0);
    CHECK(message.data != nullptr);
    ring.pop_front();
    CHECK(!ring.front());

    CHECK(ring.try_push(nullptr, 0));
    REQUIRE(ring.front());
    CHECK(ring.front().size == 0);
    ring.pop_front();
}

TEST_CASE("spsc_byte: max size fits at every offset of an empty ring") {
    SpscByteRing ring(64);
    const std::size_t max_size = ring.max_message_size();
    CHECK(max_size > 0);
    CHECK(!ring.try_reserve(max_size + 1));

    for (std::size_t offset = 0; offset < ring.capacity(); offset += 8) {
        seek_empty(ring, offset);
        CHECK(!ring.try_reserve(max_size + 1));
        auto region = ring.try_reserve(max_size);
        REQUIRE(region);
        CHECK(region.size == max_size);
        fill_pattern(region.data, max_size, offset);
        ring.commit(max_size);

        const auto message = ring.front();
        REQUIRE(message);
        CHECK(message.size == max_size);
        CHECK(matches_pattern(message.data, max_size, offset));
        ring.pop_front();
        CHECK(ring.empty_approx());
    }
}

TEST_CASE("spsc_byte: wrap writes a skip marker and keeps the record contiguous") {
    SpscByteRing ring(64);
    // Empty messages are 8 bytes; 6 of them leave 16 bytes at the end.
    for (int i = 0; i < 6; ++i) {
        REQUIRE(ring.try_push(nullptr, 0));
    }
    for (int i = 0; i < 6; ++i) {
        REQUIRE(ring.front());
        ring.pop_front();
    }
    CHECK(ring.empty_approx());

    std::array<std::uint8_t, 20> payload{};
    for (std::uint8_t i = 0; i < 20; ++i) {
        payload[i] = static_cast<std::uint8_t>(i + 1);
    }
    // Record needs 8 + 24 = 32 bytes after alignment of 20; only 16 remain.
    REQUIRE(ring.try_push(payload.data(), payload.size()));
    const auto message = ring.front();
    REQUIRE(message);
    CHECK(message.size == payload.size());
    CHECK(aligned8(message.data));
    CHECK(std::memcmp(message.data, payload.data(), payload.size()) == 0);
    ring.pop_front();
    CHECK(!ring.front());
}

TEST_CASE("spsc_byte: commit may shrink the reserved payload") {
    SpscByteRing ring(64);
    auto region = ring.try_reserve(24);
    REQUIRE(region);
    CHECK(region.size == 24);
    const std::array<std::uint8_t, 4> payload{9, 8, 7, 6};
    std::memcpy(region.data, payload.data(), payload.size());
    ring.commit(payload.size());

    const auto message = ring.front();
    REQUIRE(message);
    CHECK(message.size == payload.size());
    CHECK(std::memcmp(message.data, payload.data(), payload.size()) == 0);
    ring.pop_front();

    // Shrinking frees the unused tail of the reservation for the next record.
    CHECK(ring.try_push(payload.data(), payload.size()));
    REQUIRE(ring.front());
    ring.pop_front();
}

TEST_CASE("spsc_byte: uncommitted reservation is replaced and publishes nothing") {
    SpscByteRing ring(64);
    auto abandoned = ring.try_reserve(16);
    REQUIRE(abandoned);
    std::memset(abandoned.data, 0x5A, abandoned.size);

    const std::array<std::uint8_t, 5> payload{1, 2, 3, 4, 5};
    auto region = ring.try_reserve(payload.size());
    REQUIRE(region);
    std::memcpy(region.data, payload.data(), payload.size());
    ring.commit(payload.size());

    const auto message = ring.front();
    REQUIRE(message);
    CHECK(message.size == payload.size());
    CHECK(std::memcmp(message.data, payload.data(), payload.size()) == 0);
    ring.pop_front();
    CHECK(!ring.front());
}

TEST_CASE("spsc_byte: abandoned wrap reservation does not publish a skip marker") {
    SpscByteRing ring(64);
    seek_empty(ring, 48);  // 16 bytes remain at the end of the buffer

    auto wrap = ring.try_reserve(20);  // needs 32 bytes, so it would wrap
    REQUIRE(wrap);
    std::memset(wrap.data, 0x11, wrap.size);

    // A small record still fits in the 16-byte tail; the abandoned wrap must
    // not leave a skip marker that the consumer would observe.
    const std::array<std::uint8_t, 3> payload{7, 7, 7};
    REQUIRE(ring.try_push(payload.data(), payload.size()));

    const auto message = ring.front();
    REQUIRE(message);
    CHECK(message.size == payload.size());
    CHECK(std::memcmp(message.data, payload.data(), payload.size()) == 0);
    ring.pop_front();
    CHECK(!ring.front());
}

TEST_CASE("spsc_byte: payload pointers are 8-byte aligned") {
    SpscByteRing ring(128);
    for (std::size_t size = 0; size <= 17; ++size) {
        std::vector<std::byte> payload(size, std::byte{0x3C});
        auto region = ring.try_reserve(size);
        REQUIRE(region);
        CHECK(aligned8(region.data));
        if (size != 0) {
            std::memcpy(region.data, payload.data(), size);
        }
        ring.commit(size);

        const auto message = ring.front();
        REQUIRE(message);
        CHECK(message.size == size);
        CHECK(aligned8(message.data));
        ring.pop_front();
    }
}

TEST_CASE("spsc_byte: concurrent stress preserves order and content") {
    const std::uint64_t count = lfc_test::scaled(200'000);
    SpscByteRing ring(1024);
    const std::size_t max_size = std::min(ring.max_message_size(), std::size_t{64});

    std::thread producer([&] {
        Lcg rng(0xC0FFEEU);
        std::vector<std::byte> payload(max_size);
        for (std::uint64_t i = 0; i < count; ++i) {
            const auto size = static_cast<std::size_t>(rng.next() % (max_size + 1));
            fill_pattern(payload.data(), size, i);
            while (!ring.try_push(payload.data(), size)) {
                std::this_thread::yield();
            }
        }
    });

    Lcg rng(0xC0FFEEU);
    std::uint64_t received = 0;
    bool ordered = true;
    while (received < count) {
        const auto message = ring.front();
        if (!message) {
            std::this_thread::yield();
            continue;
        }
        const auto expected_size = static_cast<std::size_t>(rng.next() % (max_size + 1));
        ordered = ordered && message.size == expected_size &&
                  matches_pattern(message.data, message.size, received);
        ring.pop_front();
        ++received;
    }
    producer.join();
    CHECK(ordered);
    CHECK(received == count);
    CHECK(ring.empty_approx());
}

LFC_TEST_MAIN()
