#include <cstddef>
#include <cstdint>
#include <cstdio>

extern "C" {
#include "libcma/types.h"
}

#include "utils.h"

constexpr uint16_t carry_shift = 8U;

auto amount_checked_add(cma_amount_t &res, const cma_amount_t &amount_a, const cma_amount_t &amount_b) -> bool {
    uint16_t carry = 0;
    for (size_t i = 0; i < sizeof(res.data); ++i) {
        const size_t j_ind = sizeof(res.data) - i - 1;
        const uint16_t a_j = amount_a.data[j_ind];
        const uint16_t b_j = amount_b.data[j_ind];
        const uint16_t tmp = carry + a_j + b_j;
        res.data[j_ind] = static_cast<uint8_t>(tmp);
        carry = tmp >> carry_shift;
    }
    return carry == 0;
}

auto amount_checked_sub(cma_amount_t &res, const cma_amount_t &amount_a, const cma_amount_t &amount_b) -> bool {
    uint16_t borrow = 0;
    const uint16_t fix_borrow = 1 << carry_shift;
    for (size_t i = 0; i < sizeof(res.data); ++i) {
        const size_t j_ind = sizeof(res.data) - i - 1;
        const uint16_t a_j = amount_a.data[j_ind];
        const uint16_t b_j = amount_b.data[j_ind];
        uint16_t tmp = 0;
        if (borrow + b_j > a_j) {
            tmp = a_j + fix_borrow - borrow - b_j;
            borrow = 1;
        } else {
            tmp = a_j - borrow - b_j;
            borrow = 0;
        }
        res.data[j_ind] = static_cast<uint8_t>(tmp);
    }
    return borrow == 0;
}

auto is_zero(const cma_amount_t &amount) -> bool {
    static const cma_amount_t zero = {.data = {0}};
    return std::memcmp(amount.data, zero.data, sizeof(amount.data)) == 0;
}

auto amount_to_u96(const cma_amount_t &amount, uint64_t &lo, uint32_t &hi) -> bool {
    constexpr size_t low_bytes = sizeof(uint64_t);
    constexpr size_t high_bytes = sizeof(uint32_t);
    // The value fits in 96 bits only if every high byte (all but the low 12, big-endian) is zero.
    for (size_t i = 0; i < sizeof(amount.data) - low_bytes - high_bytes; ++i) {
        if (amount.data[i] != 0) {
            return false;
        }
    }
    uint32_t high = 0;
    for (size_t i = sizeof(amount.data) - low_bytes - high_bytes; i < sizeof(amount.data) - low_bytes; ++i) {
        high = (high << carry_shift) | amount.data[i];
    }
    uint64_t low = 0;
    for (size_t i = sizeof(amount.data) - low_bytes; i < sizeof(amount.data); ++i) {
        low = (low << carry_shift) | amount.data[i];
    }
    lo = low;
    hi = high;
    return true;
}

auto u96_to_amount(uint64_t lo, uint32_t hi, cma_amount_t &out) -> void {
    constexpr size_t low_bytes = sizeof(uint64_t);
    constexpr size_t high_bytes = sizeof(uint32_t);
    for (size_t i = 0; i < sizeof(out.data); ++i) {
        out.data[i] = 0;
    }
    for (size_t i = 0; i < low_bytes; ++i) {
        out.data[sizeof(out.data) - 1 - i] = static_cast<uint8_t>(lo & 0xFFU);
        lo >>= carry_shift;
    }
    for (size_t i = 0; i < high_bytes; ++i) {
        out.data[sizeof(out.data) - 1 - low_bytes - i] = static_cast<uint8_t>(hi & 0xFFU);
        hi >>= carry_shift;
    }
}

auto checked_mul(size_t a, size_t b, size_t &out) -> bool {
    return !__builtin_mul_overflow(a, b, &out);
}

auto checked_add(size_t a, size_t b, size_t &out) -> bool {
    return !__builtin_add_overflow(a, b, &out);
}
