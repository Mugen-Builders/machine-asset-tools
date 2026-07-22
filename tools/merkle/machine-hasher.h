// Copyright Cartesi and individual authors (see AUTHORS)
// SPDX-License-Identifier: LGPL-3.0-or-later
//
// This program is free software: you can redistribute it and/or modify it under
// the terms of the GNU Lesser General Public License as published by the Free
// Software Foundation, either version 3 of the License, or (at your option) any
// later version.
//
// This program is distributed in the hope that it will be useful, but WITHOUT ANY
// WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A
// PARTICULAR PURPOSE. See the GNU Lesser General Public License for more details.
//
// You should have received a copy of the GNU Lesser General Public License along
// with this program (see COPYING). If not, see <https://www.gnu.org/licenses/>.
//

#ifndef MACHINE_HASHER_H
#define MACHINE_HASHER_H

/// \file
/// \brief Hash-tree hashing, delegated to the emulator.
///
/// The Merkle code only ever needs two operations: hash a word (a leaf) and hash the concatenation
/// of two hashes (an inner node). libcartesi exports both as machine-free functions, so there is no
/// vendored keccak here: the hashes are computed by the very same code the emulator uses for its
/// own hash tree.

#include <cstring>
#include <format>
#include <stdexcept>

#include <cartesi-machine/machine-c-api.h>

#include "concepts.h"
#include "machine-hash.h"

namespace cartesi {

/// \brief Hash function used throughout the machine hash tree.
static constexpr cm_hash_function machine_hash_function = CM_HASH_KECCAK256;

namespace detail {

/// \brief Copies a freshly computed hash into its destination, checking the emulator error code.
/// \param err Error code returned by the cm_* call
/// \param computed Hash produced by the call
/// \param result Receives the hash
/// \throws std::runtime_error if the emulator reported an error
inline void store_hash(cm_error err, const cm_hash &computed, machine_hash_view result) {
    if (err != CM_ERROR_OK) {
        throw std::runtime_error{std::format("failed to compute hash: {}", cm_get_last_error_message())};
    }
    std::memcpy(result.data(), &computed, machine_hash_size);
}

} // namespace detail

/// \brief Computes the hash of data
/// \tparam D Contiguous range of byte-like elements
/// \param data Data to hash
/// \param result Receives the hash of data
/// \throws std::runtime_error if the emulator reported an error
/// \details The hash is computed into a temporary, so \p result may alias \p data.
template <ContiguousRangeOfByteLike D>
inline void get_hash(D &&data, machine_hash_view result) {
    cm_hash computed{};
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
    const auto *bytes = reinterpret_cast<const uint8_t *>(std::ranges::data(data));
    detail::store_hash(cm_get_hash(machine_hash_function, bytes, std::ranges::size(data), &computed), computed, result);
}

/// \brief Computes the hash of data
/// \tparam D Contiguous range of byte-like elements
/// \param data Data to hash
/// \returns The hash of data
/// \throws std::runtime_error if the emulator reported an error
template <ContiguousRangeOfByteLike D>
inline auto get_hash(D &&data) -> machine_hash {
    machine_hash result{};
    get_hash(std::forward<D>(data), result);
    return result;
}

/// \brief Computes the hash of concatenated hashes
/// \param left Left hash to concatenate
/// \param right Right hash to concatenate
/// \param result Receives the hash of the concatenation
/// \throws std::runtime_error if the emulator reported an error
/// \details The hash is computed into a temporary, so \p result may alias \p left or \p right.
inline void get_concat_hash(const_machine_hash_view left, const_machine_hash_view right, machine_hash_view result) {
    cm_hash computed{};
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
    const auto *left_hash = reinterpret_cast<const cm_hash *>(left.data());
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
    const auto *right_hash = reinterpret_cast<const cm_hash *>(right.data());
    detail::store_hash(cm_get_concat_hash(machine_hash_function, left_hash, right_hash, &computed), computed, result);
}

/// \brief Computes the hash of concatenated hashes
/// \param left Left hash to concatenate
/// \param right Right hash to concatenate
/// \returns The hash of the concatenation
/// \throws std::runtime_error if the emulator reported an error
inline auto get_concat_hash(const_machine_hash_view left, const_machine_hash_view right) -> machine_hash {
    machine_hash result{};
    get_concat_hash(left, right, result);
    return result;
}

} // namespace cartesi

#endif
