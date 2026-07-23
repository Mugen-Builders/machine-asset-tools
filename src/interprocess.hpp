
#ifndef INTERPROCESS_HPP
#define INTERPROCESS_HPP

// These are the minimum compiler versions verified to work
#if defined(__clang__) && defined(__clang_major__)
#if __clang_major__ < 19
#error "Clang 19 or newer is required"
#endif
#elif defined(__GNUC__) && defined(__GNUC_MINOR__)
#if __GNUC__ < 14
#error "GCC 14 or newer is required"
#endif
#elif !defined(__cppcheck__)
#error "Unsupported compiler: GCC 14+ or Clang 19+ required"
#endif

#include <bit>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <ios>
#include <optional>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>

#include <boost/container/flat_map.hpp>
#include <boost/container/flat_set.hpp>
#include <boost/container/vector.hpp>
#include <boost/container_hash/hash.hpp>
#include <boost/interprocess/allocators/allocator.hpp>
#include <boost/interprocess/exceptions.hpp>
#include <boost/interprocess/file_mapping.hpp>
#include <boost/interprocess/managed_external_buffer.hpp>
#include <boost/interprocess/mapped_region.hpp>
#include <boost/range/algorithm/find.hpp>
// #include <boost/interprocess/managed_mapped_file.hpp> // IWYU pragma: keep
#include <boost/interprocess/containers/string.hpp>
#include <boost/interprocess/offset_ptr.hpp>
#include <boost/unordered/unordered_flat_map.hpp> // IWYU pragma: keep
#include <boost/unordered/unordered_flat_set.hpp> // IWYU pragma: keep
#include <boost/unordered/unordered_node_map.hpp> // IWYU pragma: keep
#include <boost/version.hpp>

// Fixes misc-include-cleaner check
#include <boost/interprocess/creation_tags.hpp>
#include <boost/interprocess/detail/segment_manager_helper.hpp>
#include <boost/interprocess/interprocess_fwd.hpp>
#include <boost/predef.h>
#include <boost/unordered/unordered_flat_map_fwd.hpp>
#include <boost/unordered/unordered_flat_set_fwd.hpp>
#include <boost/unordered/unordered_node_map_fwd.hpp>

// Older versions of Boost.Interprocess have alignment issues, ensure it is recent
constexpr auto MINIMUM_BOOST_VERSION = 108900;
static_assert(BOOST_VERSION >= MINIMUM_BOOST_VERSION, "Boost 1.89.0 or higher required");

namespace libcma::interprocess {

// Ensure we are using a compatible 64-bit architecture with little-endian byte ordering.
// This is necessary because interprocess data structures must have consistent memory layout
// when their state is accessed across different architecture processes.
static_assert(sizeof(std::size_t) == sizeof(std::uint64_t) && sizeof(std::ptrdiff_t) == sizeof(std::uint64_t) &&
        sizeof(std::uintptr_t) == sizeof(std::uint64_t) && sizeof(void *) == sizeof(std::uint64_t) &&
        sizeof(decltype(0L)) == sizeof(std::uint64_t),
    "code assumes 64-bit architecture");
static_assert(std::endian::native == std::endian::little, "code assumes little-endian byte order");

using managed_memory = boost::interprocess::managed_external_buffer;
using void_allocator = boost::interprocess::allocator<void, managed_memory::segment_manager>;

using boost::interprocess::file_mapping;
using boost::interprocess::interprocess_exception;
using boost::interprocess::mapped_region;
// using boost::interprocess::open_or_create;
using boost::interprocess::create_only;
using boost::interprocess::create_only_t;
using boost::interprocess::open_only;
using boost::interprocess::open_only_t;
using boost::interprocess::read_write;
using boost::interprocess::unique_instance;

using basic_string = boost::interprocess::basic_string<char, std::char_traits<char>, void_allocator>;

template <typename PointedType>
using offset_ptr = boost::interprocess::offset_ptr<PointedType, std::int64_t, std::uint64_t, sizeof(std::uint64_t)>;

/// @brief Hasher for offset pointers.
class offset_ptr_hasher {
public:
    /// @brief Hash an offset pointer.
    /// @param ptr The offset pointer to hash.
    /// @returns The hash value.
    template <typename PointedType>
    constexpr auto operator()(
        const boost::interprocess::offset_ptr<PointedType, std::int64_t, std::uint64_t, sizeof(std::uint64_t)> &ptr)
        const noexcept->std::size_t {
        // Hash the offset to the hasher pointer,
        // this should be always reproducible if the hasher is also allocated in same interprocess mapped memory
        const auto offset = reinterpret_cast<std::intptr_t>(ptr.get()) - reinterpret_cast<std::intptr_t>(this);
        return boost::hash<std::intptr_t>{}(offset);
    }
};

template <typename Key, typename Value, class Hash = boost::hash<Key>, class KeyEqual = std::equal_to<> >
using unordered_node_map = boost::unordered_node_map<Key, Value, Hash, KeyEqual,
    boost::interprocess::allocator<std::pair<const Key, Value>, managed_memory::segment_manager> >;

template <typename Key, typename Value, class Hash = boost::hash<Key>, class KeyEqual = std::equal_to<> >
using unordered_flat_map = boost::unordered_flat_map<Key, Value, Hash, KeyEqual,
    boost::interprocess::allocator<std::pair<const Key, Value>, managed_memory::segment_manager> >;

template <typename Key, class Hash = boost::hash<Key>, class KeyEqual = std::equal_to<> >
using unordered_flat_set = boost::unordered_flat_set<Key, Hash, KeyEqual,
    boost::interprocess::allocator<Key, managed_memory::segment_manager> >;

template <typename Key, typename Value, class Compare>
using flat_map = boost::container::flat_map<Key, Value, Compare,
    boost::interprocess::allocator<std::pair<Key, Value>, managed_memory::segment_manager> >;

template <typename Key, class Compare>
using flat_set =
    boost::container::flat_set<Key, Compare, boost::interprocess::allocator<Key, managed_memory::segment_manager> >;

template <typename Key>
using vector = boost::container::vector<Key, boost::interprocess::allocator<Key, managed_memory::segment_manager> >;

using boost::find;
using boost::unordered::erase_if;

/// @brief File-backed memory mapping split into a raw static memory prefix and a managed heap segment.
///
/// Runtime-sized sizes are constructor arguments, with constructor-time validation that throws.
/// The mapping always operates in create-or-open mode, driven by an integrity footer (version + sizes + canary)
/// placed at the tail of the region:
///   - backing file missing  -> create a zeroed file and initialize the footer;
///   - footer pristine (zero) -> initialize a fresh managed segment;
///   - footer compatible      -> open the existing managed segment;
///   - footer incompatible    -> throw (never silently corrupt financial state).
///
/// The region is laid out as: [ static memory prefix | managed heap segment | footer ]. The static prefix is
/// exposed as a raw pointer (it holds an array, not a single POD, so the template's @c static_memory_as<T>()
/// is intentionally not ported, avoiding the @c trivial-pod.hpp dependency).
///
/// Alignment: the 64KB/page alignment of sizes is relaxed (callers pass non-aligned lengths); the region base
/// is page-aligned by @c mmap and the footer is kept 8-byte aligned relative to it.
class MappedState final {
public:
    /// Bytes reserved at the tail of the region for the integrity footer.
    static constexpr std::size_t FOOTER_RESERVE = 64;

private:
    /// @brief Footer holding metadata for compatibility checks and integrity verification.
    struct MemoryFooter final {
        /// Version for compatibility checks. v2: single-ledger records widened to uint96 balances
        /// (`[u64 lo | u32 hi | 20B address]`) and its heap amounts (virtual balances, total
        /// supply) to full 256-bit cma_amount_t — v1 drives would be silently misread.
        static constexpr std::uint64_t VERSION = 2;
        static constexpr std::uint64_t END_CANARY = 0x8960528b5239c8a6ULL; ///< Value for integrity verification.

        std::uint64_t version;            ///< Version number for compatibility checks.
        std::uint64_t memory_size;        ///< Total memory size for compatibility checks.
        std::uint64_t static_memory_size; ///< Static memory size for compatibility checks.
        std::uint64_t end_canary;         ///< Canary value for integrity verification.

        /// @brief Initialize the footer with the current version, sizes, and canary.
        auto initialize(std::uint64_t mem_size, std::uint64_t static_size) noexcept -> void {
            version = VERSION;
            memory_size = mem_size;
            static_memory_size = static_size;
            end_canary = END_CANARY;
        }

        /// @brief Check whether the footer is pristine (all fields zero).
        /// @returns True if the footer is pristine, false otherwise.
        [[nodiscard]] auto is_pristine() const noexcept -> bool {
            return version == 0 && memory_size == 0 && static_memory_size == 0 && end_canary == 0;
        }

        /// @brief Check whether the footer matches the expected version, sizes, and canary.
        /// @returns True if the footer is compatible, false otherwise.
        [[nodiscard]] auto is_compatible(std::uint64_t mem_size, std::uint64_t static_size) const noexcept -> bool {
            return version == VERSION && memory_size == mem_size && static_memory_size == static_size &&
                end_canary == END_CANARY;
        }
    };
    static_assert(sizeof(MemoryFooter) <= FOOTER_RESERVE);

    std::size_t m_memory_size;                      ///< Total mapped memory size in bytes.
    std::size_t m_static_memory_size;               ///< Size of the static memory prefix in bytes.
    std::string m_path;                             ///< Backing store path (kept for cleanup on failure).
    bool m_created_file{false};                     ///< Whether this instance created the backing file.
    bool m_file_backed{false};                      ///< True for file-backed (footer + sync); false for buffer-backed.
    std::uint8_t *m_base{nullptr};                  ///< Region base (file mapping address or caller buffer).
    file_mapping m_memory_mapping;                  ///< Memory mapping handle (file mode only).
    mapped_region m_memory_region;                  ///< Memory mapping region (file mode only).
    std::optional<managed_memory> m_managed_memory; ///< Segment manager over the heap region.

public:
    /// @brief Initialize a mapped state over the given backing file (create-or-open).
    /// @param path Path to the backing store file.
    /// @param offset Byte offset into the file at which the region starts.
    /// @param memory_size Total size of the mapped region in bytes.
    /// @param static_memory_size Size of the static memory prefix in bytes.
    /// @throws std::invalid_argument If the requested layout is invalid.
    /// @throws std::runtime_error If the backing store cannot be created/opened or is incompatible.
    MappedState(const char *path, std::size_t offset, std::size_t memory_size, std::size_t static_memory_size) :
        m_memory_size{memory_size},
        m_static_memory_size{static_memory_size},
        m_path{path},
        m_file_backed{true} {
        try {
            namespace fs = std::filesystem;
            // Validate runtime layout invariants (compile-time static_asserts in the template).
            if (memory_size == 0) {
                throw std::invalid_argument{"memory_size must be greater than 0"};
            }
            if (static_memory_size + FOOTER_RESERVE >= memory_size) {
                throw std::invalid_argument{"static_memory_size too large for memory_size"};
            }

            // Create-or-open: create a zeroed backing file when missing, otherwise validate the existing one.
            const std::size_t required_file_size = offset + memory_size;
            if (fs::exists(path)) {
                const auto status = fs::status(path);
                if (fs::is_regular_file(status)) {
                    if (fs::file_size(path) < required_file_size) {
                        throw std::runtime_error{"backing store file is smaller than required"};
                    }
                } else if (!fs::is_block_file(status) && !fs::is_character_file(status)) {
                    throw std::runtime_error{"backing store path exists but is not a regular or device file"};
                }
                // Device files: we cannot query the size, assume it is correct and zero-initialized.
            } else {
                std::ofstream file{path, std::ios::out | std::ios::binary};
                if (!file) {
                    throw std::runtime_error{"failed to create backing store file"};
                }
                file.close();
                fs::resize_file(path, required_file_size);
                m_created_file = true;
            }

            m_memory_mapping = file_mapping{path, read_write};
            m_memory_region =
                mapped_region{m_memory_mapping, read_write, static_cast<std::ptrdiff_t>(offset), memory_size};

            // Footer occupies the tail of the region; keep it 8-byte aligned relative to the page-aligned base.
            auto *base = static_cast<std::uint8_t *>(m_memory_region.get_address());
            m_base = base;
            const std::size_t footer_offset = (memory_size - sizeof(MemoryFooter)) & ~std::size_t{0x7};
            // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
            auto &footer = *reinterpret_cast<MemoryFooter *>(base + footer_offset);
            auto *heap = base + static_memory_size;
            const std::size_t heap_size = footer_offset - static_memory_size;

            if (footer.is_pristine()) {
                // Fresh backing store: write a new segment-manager header, then initialize the footer.
                m_managed_memory.emplace(create_only, heap, heap_size);
                footer.initialize(memory_size, static_memory_size);
            } else if (footer.is_compatible(memory_size, static_memory_size)) {
                // Existing compatible backing store: open the segment in place (no writes).
                m_managed_memory.emplace(open_only, heap, heap_size);
            } else {
                throw std::runtime_error{"backing store layout is incompatible (version/size/canary mismatch)"};
            }
        } catch (...) {
            // If we created the backing file, remove it so a failed init leaves no partial state behind.
            if (m_created_file) {
                std::error_code ec;
                std::filesystem::remove(m_path, ec);
            }
            throw;
        }
    }

    /// @brief Initialize a mapped state over a caller-provided buffer (no file, no footer).
    /// @param buffer Caller-owned memory region (must outlive this object); not freed here.
    /// @param memory_size Total size of the region in bytes.
    /// @param static_memory_size Size of the static memory prefix in bytes.
    /// @throws std::invalid_argument If the buffer is null or the requested layout is invalid.
    /// @note Buffer mode is non-persistent: the managed segment is always created fresh (no footer,
    /// no reopen), and @c sync() is a no-op.
    MappedState(void *buffer, std::size_t memory_size, std::size_t static_memory_size) :
        m_memory_size{memory_size},
        m_static_memory_size{static_memory_size},
        m_file_backed{false},
        m_base{static_cast<std::uint8_t *>(buffer)} {
        if (buffer == nullptr) {
            throw std::invalid_argument{"buffer must not be null"};
        }
        if (memory_size == 0) {
            throw std::invalid_argument{"memory_size must be greater than 0"};
        }
        if (static_memory_size >= memory_size) {
            throw std::invalid_argument{"static_memory_size too large for memory_size"};
        }
        auto *heap = m_base + static_memory_size;
        const std::size_t heap_size = memory_size - static_memory_size;
        m_managed_memory.emplace(create_only, heap, heap_size);
    }

    ~MappedState() noexcept = default;

    // No copy or move.
    MappedState(const MappedState &) = delete;
    MappedState(MappedState &&) = delete;
    auto operator=(const MappedState &) -> MappedState & = delete;
    auto operator=(MappedState &&) -> MappedState & = delete;

    /// @brief Flush the mapped region to the backing store (no-op for buffer-backed mappings).
    auto sync() -> void {
        if (m_file_backed) {
            m_memory_region.flush(0, m_memory_size, false);
        }
    }

    /// @brief Get the path of the backing store file (nullptr for buffer-backed mappings).
    /// @returns The path of the backing store file, or nullptr.
    [[nodiscard]] auto path() const noexcept -> const char * {
        return m_file_backed ? m_memory_mapping.get_name() : nullptr;
    }

    /// @brief Get the segment manager over the heap memory region.
    /// @returns The managed memory managing the heap region.
    [[nodiscard]] auto managed() noexcept -> managed_memory & {
        return *m_managed_memory;
    }

    /// @brief Get the segment manager pointer of the heap memory region.
    /// @returns Pointer to the segment manager, used by allocators and named-object construction.
    [[nodiscard]] auto segment_manager() noexcept -> managed_memory::segment_manager * {
        return m_managed_memory->get_segment_manager();
    }

    /// @brief Get a pointer to the start of the static memory prefix.
    /// @returns Pointer to the static memory region (the region base).
    [[nodiscard]] auto static_memory() noexcept -> std::uint8_t * {
        return m_base;
    }
};

inline auto remove(const char *file_name) -> void {
    boost::interprocess::file_mapping::remove(file_name);
}

} // namespace libcma::interprocess

#endif // INTERPROCESS_HPP
