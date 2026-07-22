#ifndef CMA_UTILS_H
#define CMA_UTILS_H

#include <cstddef> // for size_t
#include <cstring> // for string class
#include <exception>
#include <string> // for string class

extern "C" {
#include "libcma/types.h"
}

auto amount_checked_add(cma_amount_t &res, const cma_amount_t &amount_a, const cma_amount_t &amount_b) -> bool;
auto amount_checked_sub(cma_amount_t &res, const cma_amount_t &amount_a, const cma_amount_t &amount_b) -> bool;
auto is_zero(const cma_amount_t &amount) -> bool;

// Convert a 256-bit big-endian amount to a 96-bit value split as low 64 bits + high 32 bits.
// Returns false (without writing out) if the amount does not fit in 96 bits (any high byte set).
auto amount_to_u96(const cma_amount_t &amount, uint64_t &lo, uint32_t &hi) -> bool;
// Convert a 96-bit value (low 64 bits + high 32 bits) to a 256-bit big-endian amount.
auto u96_to_amount(uint64_t lo, uint32_t hi, cma_amount_t &out) -> void;

// Overflow-checked size_t arithmetic. Return false (without writing out) when the operation
// overflows size_t; used to guard drive/heap size computations against wraparound.
[[nodiscard]] auto checked_mul(size_t a, size_t b, size_t &out) -> bool;
[[nodiscard]] auto checked_add(size_t a, size_t b, size_t &out) -> bool;

// Custom exception class
class CmaException : public std::exception {
private:
    std::string message;
    int errorCode;

public:
    // Constructor to initialize message and error code
    CmaException(std::string msg, int code) : message(std::move(msg)), errorCode(code) {}

    // Override the what() method to return the error message
    [[nodiscard]]
    auto what() const noexcept -> const char * override {
        return message.c_str();
    }

    // Method to get the custom error code
    [[nodiscard]]
    auto code() const noexcept -> int {
        return errorCode;
    }
};

#endif // CMA_UTILS_H
