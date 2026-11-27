// Host test fake (tests/test_writetrack.cpp): a 64-bit FNV-1a in place of XXH3 (the device build uses xxHash).
#pragma once
#include <cstddef>
#include <cstdint>
inline std::uint64_t XXH3_64bits(const void* data, std::size_t size) {
    const auto* p = static_cast<const unsigned char*>(data);
    std::uint64_t h = 1469598103934665603ull;
    for (std::size_t i = 0; i < size; ++i) {
        h = (h ^ p[i]) * 1099511628211ull;
    }
    return h;
}
