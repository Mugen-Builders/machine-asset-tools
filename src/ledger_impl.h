#ifndef CMA_LEDGER_IMPL_H
#define CMA_LEDGER_IMPL_H

#include <array>
#include <cstddef>
#include <string> // for string class
#include <unordered_map>

extern "C" {
#include "libcma/ledger.h"
#include "libcma/types.h"
}

#include "interprocess.hpp"

namespace interprocess = libcma::interprocess;

enum : uint8_t {
    CMA_LEDGER_ASSET_TYPE_SIZE = 1,
    CMA_LEDGER_ASSET_ARRAY_KEY_TYPE_IND = 0,
    CMA_LEDGER_ASSET_ARRAY_KEY_ADDRESS_IND = CMA_LEDGER_ASSET_ARRAY_KEY_TYPE_IND + CMA_LEDGER_ASSET_TYPE_SIZE,
    CMA_LEDGER_ASSET_ARRAY_KEY_ID_IND = CMA_LEDGER_ASSET_ARRAY_KEY_ADDRESS_IND + CMA_ABI_ADDRESS_LENGTH,
    CMA_LEDGER_ASSET_MAP_KEY_SIZE = CMA_LEDGER_ASSET_TYPE_SIZE + CMA_ABI_ADDRESS_LENGTH + CMA_ABI_ID_LENGTH,
};

enum : uint64_t {
    CMA_LEDGER_MAGIC = 0x6de6c7b338afbad6,
    CMA_HASH_PAIR_CTE = 0x9e3779b9,
    CMA_HASH_PAIR_LSHIFT = 6,
    CMA_HASH_PAIR_RSHIFT = 2,
};

using cma_ledger_asset_struct_t = struct cma_ledger_asset_struct {
    cma_ledger_asset_type_t type;
    cma_token_address_t token_address;
    cma_token_id_t token_id;
    cma_amount_t supply;
};

// using cma_ledger_account_t = struct cma_ledger_account {
//     cma_ledger_account_t account;
//     cma_token_address_t token_address;
//     cma_token_id_t token_id;
//     cma_amount_t supply;
// };

struct hash_pair {
    template <class T1, class T2>
    auto operator()(const std::pair<T1, T2> &pair_ref) const -> size_t {
        const size_t hash1 = std::hash<T1>{}(pair_ref.first);
        const size_t hash2 = std::hash<T2>{}(pair_ref.second);
        return hash1 ^ (hash2 + CMA_HASH_PAIR_CTE + (hash1 << CMA_HASH_PAIR_LSHIFT) + (hash1 >> CMA_HASH_PAIR_RSHIFT));
    }
};

using cma_ledger_asset_key_bytes_t = std::array<uint8_t, CMA_LEDGER_ASSET_MAP_KEY_SIZE>;

using cma_map_key_t = std::pair<cma_ledger_account_id_t, cma_ledger_asset_id_t>;

using cma_ledger_single_balance_t = struct alignas(32) cma_ledger_single_balance {
    uint64_t balance_lo;       // account balance in the single asset, low 64 bits (little-endian in the drive)
    uint32_t balance_hi;       // account balance high 32 bits (uint96 total: hi * 2^64 + lo)
    cma_abi_address_t address; // owner wallet address (20 bytes)
};
static_assert(sizeof(cma_ledger_single_balance_t) == 32);
static_assert(alignof(cma_ledger_single_balance_t) == 32);
static_assert(offsetof(cma_ledger_single_balance_t, address) == 12);

class cma_ledger_base {
private:
    uint64_t magic = CMA_LEDGER_MAGIC;

protected:
    /// @brief Persist the backing store after a mutation. Default no-op (transient backends);
    /// memory-mapped backends override this to flush their drive.
    virtual void flush();

public:
    cma_ledger_base() = default;
    // Polymorphic owner of placement-new'd state / memory mappings: virtual dtor so cma_ledger_fini
    // (which destroys through cma_ledger_base*) runs the derived destructor; non-copyable/non-movable.
    virtual ~cma_ledger_base();
    cma_ledger_base(const cma_ledger_base &) = delete;
    auto operator=(const cma_ledger_base &) -> cma_ledger_base & = delete;
    cma_ledger_base(cma_ledger_base &&) = delete;
    auto operator=(cma_ledger_base &&) -> cma_ledger_base & = delete;

    [[nodiscard]] auto is_initialized() const -> bool;

    virtual void clear() = 0;

    virtual auto get_asset_count() -> size_t = 0;
    virtual void retrieve_asset(cma_ledger_asset_id_t *asset_id, cma_token_address_t *token_address,
        cma_token_id_t *token_id, cma_amount_t *out_total_supply, cma_ledger_asset_type_t &asset_type,
        cma_ledger_retrieve_operation_t operation) = 0;
    [[nodiscard]] virtual auto find_asset(cma_ledger_asset_id_t asset_id, cma_ledger_asset_type_t *asset_type,
        cma_token_address_t *token_address, cma_token_id_t *token_id, cma_amount_t *supply) -> bool = 0;

    virtual auto get_account_count() -> size_t = 0;
    [[nodiscard]] virtual auto find_account(cma_ledger_account_id_t account_id, cma_ledger_account_t *account,
        size_t *n_balances) -> bool = 0;
    virtual void retrieve_account(cma_ledger_account_id_t *account_id, cma_ledger_account_t *account,
        const void *addr_accid, size_t *n_balances, cma_ledger_account_type_t &account_type,
        cma_ledger_retrieve_operation_t operation) = 0;

    virtual void set_asset_supply(cma_ledger_asset_id_t asset_id, cma_amount_t &supply) = 0;
    virtual void get_account_asset_balance(cma_ledger_asset_id_t asset_id, cma_ledger_account_id_t account_id,
        cma_amount_t *balance, cma_ledger_account_balance_info_t *account_balance_info) = 0;
    virtual void set_account_asset_balance(cma_ledger_asset_id_t asset_id, cma_ledger_account_id_t account_id,
        const cma_amount_t &balance) = 0;

    // Concrete shared op logic (uses the virtual asset/account/balance primitives + flush()).
    // The single-asset backend overrides these for its width-checked semantics.
    virtual void deposit(cma_ledger_asset_id_t asset_id, cma_ledger_account_id_t to_account_id,
        const cma_amount_t &deposit);
    virtual void withdraw(cma_ledger_asset_id_t asset_id, cma_ledger_account_id_t from_account_id,
        const cma_amount_t &withdrawal);
    virtual void transfer(cma_ledger_asset_id_t asset_id, cma_ledger_account_id_t from_account_id,
        cma_ledger_account_id_t to_account_id, const cma_amount_t &amount);
};

class cma_ledger_basic : public cma_ledger_base {
private:
    using cma_ledger_asset_key_t = std::string;
    using cma_ledger_account_key_t = std::string;
    using lassid_to_asset_t = std::unordered_map<cma_ledger_asset_id_t, cma_ledger_asset_struct_t>;
    using asset_to_lassid_t = std::unordered_map<cma_ledger_asset_key_t, cma_ledger_asset_id_t>;
    using laccid_to_account_t = std::unordered_map<cma_ledger_account_id_t, cma_ledger_account_t>;
    using account_to_laccid_t = std::unordered_map<cma_ledger_account_key_t, cma_ledger_account_id_t>;
    using account_asset_map_t = std::unordered_map<cma_map_key_t, cma_amount_t, hash_pair>;

    lassid_to_asset_t lassid_to_asset;
    asset_to_lassid_t asset_to_lassid;
    laccid_to_account_t laccid_to_account;
    account_to_laccid_t account_to_laccid;
    account_asset_map_t account_asset_balance;

public:
    cma_ledger_basic() = default;

    void clear() override;
    auto get_asset_count() -> size_t override;
    void retrieve_asset(cma_ledger_asset_id_t *asset_id, cma_token_address_t *token_address, cma_token_id_t *token_id,
        cma_amount_t *out_total_supply, cma_ledger_asset_type_t &asset_type,
        cma_ledger_retrieve_operation_t operation) override;
    auto find_asset(cma_ledger_asset_id_t asset_id, cma_ledger_asset_type_t *asset_type,
        cma_token_address_t *token_address, cma_token_id_t *token_id, cma_amount_t *supply) -> bool override;

    auto get_account_count() -> size_t override;
    auto find_account(cma_ledger_account_id_t account_id, cma_ledger_account_t *account, size_t *n_balances)
        -> bool override;
    void retrieve_account(cma_ledger_account_id_t *account_id, cma_ledger_account_t *account, const void *addr_accid,
        size_t *n_balances, cma_ledger_account_type_t &account_type,
        cma_ledger_retrieve_operation_t operation) override;

    void set_asset_supply(cma_ledger_asset_id_t asset_id, cma_amount_t &supply) override;
    void get_account_asset_balance(cma_ledger_asset_id_t asset_id, cma_ledger_account_id_t account_id,
        cma_amount_t *balance, cma_ledger_account_balance_info_t *account_balance_info) override;
    void set_account_asset_balance(cma_ledger_asset_id_t asset_id, cma_ledger_account_id_t account_id,
        const cma_amount_t &balance) override;

    // deposit/withdraw/transfer are inherited from cma_ledger_base (transient: flush() is a no-op).
};

// Map design (see NOTES.md "Spec #3"). Each entity keeps a *bidirectional* index:
//   forward  id -> struct   (lassid_to_asset / laccid_to_account): the hot path, looked up by the
//                            compact uint64 id on every deposit/withdraw/transfer/get/set-balance.
//   reverse  keybytes -> id (asset_to_lassid / account_to_laccid): used by the C API retrieve_* to
//                            locate by address/token; stores only the 8-byte id, not the struct.
// These cannot be collapsed to one map without either O(n) by-id lookups or making the 32-byte key
// the canonical id — the latter breaks the uint64 C ABI ids and bloats the (asset,account) balance
// key, so it is deferred to a dedicated "single id representation" spec.
// TODO (future spec): single id representation + drop the (asset,account) pair map in favor of
// per-account withdrawable/virtual balance lists.

class cma_ledger_memory : public cma_ledger_base {
private:
    typedef enum {
        CMA_LEDGER_BALANCE_TYPE_VIRTUAL,
        CMA_LEDGER_BALANCE_TYPE_WITHDRAWABLE,
    } cma_balance_type_t;

    using cma_ledger_account_virtual_balance_t = struct cma_ledger_account_virtual_balance {
        cma_amount_t amount;
    };

    using cma_ledger_offset_balance_ptr_t = interprocess::offset_ptr<cma_ledger_account_balance_t>;
    using cma_ledger_offset_virtual_balance_ptr_t = interprocess::offset_ptr<cma_ledger_account_virtual_balance_t>;

    using cma_balance_t = struct cma_balance {
        cma_balance_type_t type;
        cma_ledger_offset_balance_ptr_t withdrawable_balance;
        cma_ledger_offset_virtual_balance_ptr_t virtual_balance;
    };
    using cma_ledger_offset_balance_struct_ptr_t = interprocess::offset_ptr<cma_balance_t>;
    // using cma_ledger_balance_set_t = interprocess::unordered_flat_set<cma_map_key_t>;

    using cma_ledger_account_struct_t = struct cma_ledger_account_struct {
        cma_ledger_account_t account;
        size_t n_balances;
    };

    using cma_ledger_account_key_bytes_t = std::array<uint8_t, CMA_ABI_ID_LENGTH>;
    using lassid_to_asset_t = interprocess::unordered_node_map<cma_ledger_asset_id_t, cma_ledger_asset_struct_t>;
    using asset_to_lassid_t = interprocess::unordered_node_map<cma_ledger_asset_key_bytes_t, cma_ledger_asset_id_t>;
    using laccid_to_account_t = interprocess::unordered_node_map<cma_ledger_account_id_t, cma_ledger_account_struct_t>;
    using account_to_laccid_t =
        interprocess::unordered_node_map<cma_ledger_account_key_bytes_t, cma_ledger_account_id_t>;
    using account_asset_map_t = interprocess::unordered_node_map<cma_map_key_t, cma_balance_t, hash_pair>;

    // using balance_list_t = cma_ledger_account_balance_t*;
    using virtual_balance_list_t = interprocess::vector<cma_ledger_account_virtual_balance_t>;
    using balance_key_list_t = interprocess::vector<cma_map_key_t>;

    size_t max_accounts;
    size_t max_assets;
    size_t max_balances;
    size_t mem_offset;

    /// File- or buffer-backed mapping owning the region (buffer mode for the buffer constructor).
    interprocess::MappedState m_state;
    cma_ledger_account_balance_t *balances; ///< Static-prefix balance array (in file region or caller buffer).
    interprocess::managed_memory &m_memory; ///< Managed segment holding the ledger maps.
    interprocess::void_allocator &m_allocator;

    // balance_list_t &balances;
    virtual_balance_list_t &virtual_balances;
    lassid_to_asset_t &lassid_to_asset;
    asset_to_lassid_t &asset_to_lassid;
    laccid_to_account_t &laccid_to_account;
    account_to_laccid_t &account_to_laccid;
    account_asset_map_t &account_asset_balance;
    balance_key_list_t &last_balances;
    balance_key_list_t &last_virtual_balances;
    cma_ledger_asset_id_t &next_asset_id;
    cma_ledger_account_id_t &next_account_id;
    cma_ledger_asset_id_t &base_asset_id;
    bool &base_asset_id_defined;

    /// @brief Flush the file-backed mapping to its backing store (no-op for the buffer backend).
    void flush() override;

public:
    cma_ledger_memory(const char *memory_file_name, size_t offset, size_t mem_length, size_t n_accounts,
        size_t n_assets, size_t n_balances);
    cma_ledger_memory(void *mem_ptr, size_t mem_length, size_t n_accounts, size_t n_assets, size_t n_balances);

    static auto estimate_required_size(size_t n_accounts, size_t n_assets, size_t n_balances) -> size_t;
    void clear() override;
    auto get_asset_count() -> size_t override;
    void retrieve_asset(cma_ledger_asset_id_t *asset_id, cma_token_address_t *token_address, cma_token_id_t *token_id,
        cma_amount_t *out_total_supply, cma_ledger_asset_type_t &asset_type,
        cma_ledger_retrieve_operation_t operation) override;
    auto find_asset(cma_ledger_asset_id_t asset_id, cma_ledger_asset_type_t *asset_type,
        cma_token_address_t *token_address, cma_token_id_t *token_id, cma_amount_t *supply) -> bool override;
    auto remove_asset(cma_ledger_asset_id_t asset_id) -> void;

    auto get_account_count() -> size_t override;
    auto find_account(cma_ledger_account_id_t account_id, cma_ledger_account_t *account, size_t *n_balances)
        -> bool override;
    void retrieve_account(cma_ledger_account_id_t *account_id, cma_ledger_account_t *account, const void *addr_accid,
        size_t *n_balances, cma_ledger_account_type_t &account_type,
        cma_ledger_retrieve_operation_t operation) override;
    auto remove_account(cma_ledger_account_id_t account_id) -> void;

    void set_asset_supply(cma_ledger_asset_id_t asset_id, cma_amount_t &supply) override;
    void get_account_asset_balance(cma_ledger_asset_id_t asset_id, cma_ledger_account_id_t account_id,
        cma_amount_t *balance, cma_ledger_account_balance_info_t *account_balance_info) override;
    void set_account_asset_balance(cma_ledger_asset_id_t asset_id, cma_ledger_account_id_t account_id,
        const cma_amount_t &balance) override;

    // deposit/withdraw/transfer are inherited from cma_ledger_base; flush() (overridden above)
    // persists the drive after each mutation.

    auto get_balances() -> cma_ledger_account_balance_t *;
    auto get_balances_size() -> size_t;
    auto get_mem_offset() -> size_t;
};

// Single-asset ledger backend: one immutable asset (Ether or one ERC20). Withdrawable balances
// (wallet-address accounts) live as 32-byte drive records capped at 96 bits; virtual balances
// (internal/account-id accounts) and the total supply are full 256-bit amounts. Withdrawable
// records sit in the drive static prefix; virtual balances live in a heap vector — the same
// two-tier scheme as cma_ledger_memory, but specialized to a single asset (no asset maps, and the
// per-account balance location is folded into the account record).
class cma_ledger_single : public cma_ledger_base {
private:
    using single_account_key_bytes_t = std::array<uint8_t, CMA_ABI_ID_LENGTH>;

    enum class balance_kind : uint8_t {
        NONE = 0,     ///< Account has no (non-zero) balance and occupies no slot.
        WITHDRAWABLE, ///< Balance stored in the drive records array (index into it).
        VIRTUAL,      ///< Balance stored in the heap virtual_balances vector (index into it).
    };

    using cma_single_account_t = struct cma_single_account {
        cma_ledger_account_t account; ///< Account identity (type + address/account_id).
        balance_kind kind;            ///< Where this account's single balance lives.
        size_t index;                 ///< Index into the drive records or virtual_balances.
    };

    using id_to_account_t = interprocess::unordered_node_map<cma_ledger_account_id_t, cma_single_account_t>;
    using account_to_id_t = interprocess::unordered_node_map<single_account_key_bytes_t, cma_ledger_account_id_t>;
    using virtual_balance_list_t = interprocess::vector<cma_amount_t>;
    using id_list_t = interprocess::vector<cma_ledger_account_id_t>;

    size_t max_accounts; ///< Capacity of the withdrawable drive records array.
    size_t mem_offset;   ///< Byte offset of the region within the backing file.

    interprocess::MappedState m_state;      ///< File- or buffer-backed mapping owning the region.
    cma_ledger_single_balance_t *records;   ///< Drive records array (static prefix of the region).
    interprocess::managed_memory &m_memory; ///< Managed segment holding the heap structures.
    interprocess::void_allocator &m_allocator;

    id_to_account_t &id_to_account;             ///< account_id -> account record.
    account_to_id_t &account_to_id;             ///< 32-byte identity key -> account_id.
    virtual_balance_list_t &virtual_balances;   ///< Heap balances for virtual (non-withdrawable) accounts.
    id_list_t &last_balances;                   ///< Drive index -> owning account_id (for swap-compaction).
    id_list_t &last_virtual_balances;           ///< Virtual index -> owning account_id (for swap-compaction).
    cma_ledger_account_id_t &next_account_id;   ///< Next sequential account id.
    cma_amount_t &total_supply;                 ///< Total supply of the single asset (full 256-bit).
    cma_ledger_asset_type_t &stored_asset_type; ///< Immutable asset type (BASE or TOKEN_ADDRESS).
    cma_token_address_t &stored_token_address;  ///< Immutable token address (for ERC20).
    bool &asset_defined;                        ///< Whether the asset descriptor has been initialized.

    void flush() override;
    void define_or_validate_asset(cma_ledger_asset_type_t asset_type, const cma_token_address_t *token_address);

public:
    cma_ledger_single(const char *memory_file_name, size_t offset, size_t mem_length, size_t n_accounts,
        cma_ledger_asset_type_t asset_type, const cma_token_address_t *token_address);
    cma_ledger_single(void *mem_ptr, size_t mem_length, size_t n_accounts, cma_ledger_asset_type_t asset_type,
        const cma_token_address_t *token_address);

    static auto estimate_required_size(size_t n_accounts) -> size_t;

    void clear() override;
    auto get_asset_count() -> size_t override;
    void retrieve_asset(cma_ledger_asset_id_t *asset_id, cma_token_address_t *token_address, cma_token_id_t *token_id,
        cma_amount_t *out_total_supply, cma_ledger_asset_type_t &asset_type,
        cma_ledger_retrieve_operation_t operation) override;
    auto find_asset(cma_ledger_asset_id_t asset_id, cma_ledger_asset_type_t *asset_type,
        cma_token_address_t *token_address, cma_token_id_t *token_id, cma_amount_t *supply) -> bool override;

    auto get_account_count() -> size_t override;
    auto find_account(cma_ledger_account_id_t account_id, cma_ledger_account_t *account, size_t *n_balances)
        -> bool override;
    void retrieve_account(cma_ledger_account_id_t *account_id, cma_ledger_account_t *account, const void *addr_accid,
        size_t *n_balances, cma_ledger_account_type_t &account_type,
        cma_ledger_retrieve_operation_t operation) override;
    auto remove_account(cma_ledger_account_id_t account_id) -> void;

    void set_asset_supply(cma_ledger_asset_id_t asset_id, cma_amount_t &supply) override;
    void get_account_asset_balance(cma_ledger_asset_id_t asset_id, cma_ledger_account_id_t account_id,
        cma_amount_t *balance, cma_ledger_account_balance_info_t *account_balance_info) override;
    void set_account_asset_balance(cma_ledger_asset_id_t asset_id, cma_ledger_account_id_t account_id,
        const cma_amount_t &balance) override;

    void deposit(cma_ledger_asset_id_t asset_id, cma_ledger_account_id_t to_account_id,
        const cma_amount_t &deposit) override;
    void withdraw(cma_ledger_asset_id_t asset_id, cma_ledger_account_id_t from_account_id,
        const cma_amount_t &withdrawal) override;
    void transfer(cma_ledger_asset_id_t asset_id, cma_ledger_account_id_t from_account_id,
        cma_ledger_account_id_t to_account_id, const cma_amount_t &amount) override;

    auto get_balances() -> cma_ledger_single_balance_t *;
    auto get_balances_size() -> size_t;
    auto get_mem_offset() -> size_t;
};

#endif // CMA_LEDGER_IMPL_H
