// SPDX-License-Identifier: MIT
#include <array>
#include <cstdio>

#include <lfc/lfc.hpp>

int main() {
    lfc::SpscRing<int> ring(4);
    if (!ring.try_push(42)) {
        return 1;
    }
    const auto value = ring.try_pop();

    lfc::SpscByteRing bytes(64);
    const std::array<char, 2> payload{'o', 'k'};
    if (!bytes.try_push(payload.data(), payload.size())) {
        return 1;
    }
    const auto message = bytes.front();
    if (!message || message.size != payload.size()) {
        return 1;
    }
    bytes.pop_front();

    std::printf("lfc %s: popped %d\n", LFC_VERSION_STRING, value.value_or(-1));
    return value == 42 ? 0 : 1;
}
