#include <algorithm>
#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <span>
#include <tuple>
#include <utility>

extern "C" {
#include "libcma/ledger.h"
#include "libcma/types.h"
}

#include "ledger_impl.h"
#include "utils.h"

/*
 * Aux
 */

namespace {

auto is_one(const cma_amount_t &amount) -> bool {
    static const cma_amount_t one = {
        .data = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1}};
    return std::memcmp(amount.data, one.data, sizeof(amount.data)) == 0;
}

auto start_with_zeros(const uint8_t *data, size_t len) -> bool {
    static const uint8_t zero[32] = {0};
    if (len > 32) {
        throw CmaException("len too big to compare with zero array", -EINVAL);
    }
    return std::memcmp(data, zero, len) == 0;
}

// Compute count * elem_size for a drive static-prefix size, throwing on size_t overflow so an
// oversized account/balance count can never wrap to a small (undersized) mapping that would then be
// indexed out of bounds.
static auto checked_prefix_bytes(size_t count, size_t elem_size) -> size_t {
    size_t bytes = 0;
    if (!checked_mul(count, elem_size, bytes)) {
        throw CmaException("drive static-prefix size overflow", -EOVERFLOW);
    }
    return bytes;
}

} // namespace

/*
 * Ledger class
 */

cma_ledger_base::~cma_ledger_base() {
    magic = 0;
}

auto cma_ledger_base::is_initialized() const -> bool {
    return magic == CMA_LEDGER_MAGIC;
}

void cma_ledger_base::flush() {
    // Default: transient backend, nothing to persist. Memory-mapped backends override this.
}

// Shared deposit/withdraw/transfer logic for the generic backends (cma_ledger_basic,
// cma_ledger_memory). Built on the virtual asset/account/balance primitives plus the flush() hook
// (a no-op for transient backends). The single-asset backend overrides these for 64-bit semantics.
void cma_ledger_base::deposit(cma_ledger_asset_id_t asset_id, cma_ledger_account_id_t to_account_id,
    const cma_amount_t &deposit) {
    // 1: check asset
    if (is_zero(deposit)) {
        throw CmaException("Can't deposit zero", CMA_LEDGER_ERROR_BALANCE_OVERFLOW);
    }
    cma_amount_t curr_supply = {};
    cma_ledger_asset_type_t asset_type = CMA_LEDGER_ASSET_TYPE_ID;
    if (!find_asset(asset_id, &asset_type, nullptr, nullptr, &curr_supply)) {
        throw CmaException("Asset by id not found", CMA_LEDGER_ERROR_ASSET_NOT_FOUND);
    }

    cma_amount_t new_supply = {};
    if (!amount_checked_add(new_supply, curr_supply, deposit)) {
        throw CmaException("Asset supply overflow", CMA_LEDGER_ERROR_SUPPLY_OVERFLOW);
    }
    if (asset_type == CMA_LEDGER_ASSET_TYPE_TOKEN_ADDRESS_ID && (!is_zero(curr_supply) || !is_one(deposit))) {
        throw CmaException("Can't deposit type id asset and end with higher amounts than 1",
            CMA_LEDGER_ERROR_SUPPLY_OVERFLOW);
    }

    // 2: check account
    if (!find_account(to_account_id, nullptr, nullptr)) {
        throw CmaException("Account by id not found", CMA_LEDGER_ERROR_ACCOUNT_NOT_FOUND);
    }
    // 3: check amount
    cma_amount_t curr_balance = {};
    get_account_asset_balance(asset_id, to_account_id, &curr_balance, nullptr);

    cma_amount_t new_balance = {};
    if (!amount_checked_add(new_balance, curr_balance, deposit)) {
        throw CmaException("Asset balance overflow", CMA_LEDGER_ERROR_BALANCE_OVERFLOW);
    }

    // 4: update account balance
    set_account_asset_balance(asset_id, to_account_id, new_balance);

    // 5: update asset supply
    set_asset_supply(asset_id, new_supply);

    // 6: flush
    flush();
}

void cma_ledger_base::withdraw(cma_ledger_asset_id_t asset_id, cma_ledger_account_id_t from_account_id,
    const cma_amount_t &withdrawal) {
    // 1: check asset
    cma_amount_t curr_supply = {};
    if (!find_asset(asset_id, nullptr, nullptr, nullptr, &curr_supply)) {
        throw CmaException("Asset by id not found", CMA_LEDGER_ERROR_ASSET_NOT_FOUND);
    }

    cma_amount_t new_supply = {};
    if (!amount_checked_sub(new_supply, curr_supply, withdrawal)) {
        throw CmaException("Asset supply underflow", CMA_LEDGER_ERROR_SUPPLY_OVERFLOW);
    }
    // 2: check account
    if (!find_account(from_account_id, nullptr, nullptr)) {
        throw CmaException("Account by id not found", CMA_LEDGER_ERROR_ACCOUNT_NOT_FOUND);
    }
    // 3: check amount
    cma_amount_t curr_balance = {};
    get_account_asset_balance(asset_id, from_account_id, &curr_balance, nullptr);

    cma_amount_t new_balance = {};
    if (!amount_checked_sub(new_balance, curr_balance, withdrawal)) {
        throw CmaException("Insufficient funds", CMA_LEDGER_ERROR_INSUFFICIENT_FUNDS);
    }

    // 4: update account balance
    set_account_asset_balance(asset_id, from_account_id, new_balance);

    // 5: update asset supply
    set_asset_supply(asset_id, new_supply);

    // 6: flush
    flush();
}

void cma_ledger_base::transfer(cma_ledger_asset_id_t asset_id, cma_ledger_account_id_t from_account_id,
    cma_ledger_account_id_t to_account_id, const cma_amount_t &amount) {
    // 1: check asset
    cma_amount_t curr_supply = {};
    if (!find_asset(asset_id, nullptr, nullptr, nullptr, &curr_supply)) {
        throw CmaException("Asset by id not found", CMA_LEDGER_ERROR_ASSET_NOT_FOUND);
    }

    // 2: check account from
    if (from_account_id == to_account_id) {
        throw CmaException("Account from equal to account to", -EINVAL);
    }
    if (!find_account(from_account_id, nullptr, nullptr)) {
        throw CmaException("Account from not found", CMA_LEDGER_ERROR_ACCOUNT_NOT_FOUND);
    }
    // 3: check amount from
    cma_amount_t curr_balance_from = {};
    get_account_asset_balance(asset_id, from_account_id, &curr_balance_from, nullptr);

    cma_amount_t new_balance_from = {};
    if (!amount_checked_sub(new_balance_from, curr_balance_from, amount)) {
        throw CmaException("Insufficient funds", CMA_LEDGER_ERROR_INSUFFICIENT_FUNDS);
    }

    // 4: check account to
    if (!find_account(to_account_id, nullptr, nullptr)) {
        throw CmaException("Account to not found", CMA_LEDGER_ERROR_ACCOUNT_NOT_FOUND);
    }
    // 5: check amount to
    cma_amount_t curr_balance_to = {};
    get_account_asset_balance(asset_id, to_account_id, &curr_balance_to, nullptr);

    cma_amount_t new_balance_to = {};
    if (!amount_checked_add(new_balance_to, curr_balance_to, amount)) {
        throw CmaException("Balance overflow", CMA_LEDGER_ERROR_BALANCE_OVERFLOW);
    }

    // 6: update account balances
    set_account_asset_balance(asset_id, from_account_id, new_balance_from);
    set_account_asset_balance(asset_id, to_account_id, new_balance_to);

    // 7: flush
    flush();
}

void cma_ledger_basic::clear() {
    account_to_laccid.clear();
    laccid_to_account.clear();
    asset_to_lassid.clear();
    lassid_to_asset.clear();
    account_asset_balance.clear();
}

auto cma_ledger_basic::get_asset_count() -> size_t {
    return lassid_to_asset.size();
}

auto cma_ledger_basic::find_asset(cma_ledger_asset_id_t asset_id, cma_ledger_asset_type_t *asset_type,
    cma_token_address_t *token_address, cma_token_id_t *token_id, cma_amount_t *supply) -> bool {
    const auto find_result = lassid_to_asset.find(asset_id);
    if (find_result == lassid_to_asset.end()) {
        return false;
    }

    if (asset_type != nullptr) {
        *asset_type = find_result->second.type;
    }

    // asset found
    switch (find_result->second.type) {
        case CMA_LEDGER_ASSET_TYPE_ID:
            break;
        case CMA_LEDGER_ASSET_TYPE_TOKEN_ADDRESS:
            if (token_address != nullptr) {
                std::ignore = std::copy_n(std::begin(find_result->second.token_address.data), CMA_ABI_ADDRESS_LENGTH,
                    std::begin(token_address->data));
            }
            break;
        case CMA_LEDGER_ASSET_TYPE_TOKEN_ADDRESS_ID:
        case CMA_LEDGER_ASSET_TYPE_TOKEN_ADDRESS_ID_AMOUNT:
            if (token_address != nullptr) {
                std::ignore = std::copy_n(std::begin(find_result->second.token_address.data), CMA_ABI_ADDRESS_LENGTH,
                    std::begin(token_address->data));
            }
            if (token_id != nullptr) {
                std::ignore = std::copy_n(std::begin(find_result->second.token_id.data), CMA_ABI_ID_LENGTH,
                    std::begin(token_id->data));
            }
            break;
        default:
            // shouldn't be here (wrongly added to map)
            throw CmaException("Invalid asset type", -EINVAL);
    }
    if (supply != nullptr) {
        std::ignore =
            std::copy_n(std::begin(find_result->second.supply.data), CMA_ABI_U256_LENGTH, std::begin(supply->data));
    }
    return true;
}

void cma_ledger_basic::set_asset_supply(cma_ledger_asset_id_t asset_id, cma_amount_t &supply) {
    auto find_result = lassid_to_asset.find(asset_id);
    if (find_result == lassid_to_asset.end()) {
        throw CmaException("Asset by id not found", CMA_LEDGER_ERROR_ASSET_NOT_FOUND);
    }

    std::ignore =
        std::copy_n(std::begin(supply.data), CMA_ABI_U256_LENGTH, std::begin(find_result->second.supply.data));
}

void cma_ledger_basic::retrieve_asset(cma_ledger_asset_id_t *asset_id, cma_token_address_t *token_address,
    cma_token_id_t *token_id, cma_amount_t *out_total_supply, cma_ledger_asset_type_t &asset_type,
    cma_ledger_retrieve_operation_t operation) {

    const size_t curr_size = get_asset_count();

    switch (asset_type) {
        case CMA_LEDGER_ASSET_TYPE_ID: {
            // find by id, create with no address and id (don't create asset to lassid)

            // 1: look for asset
            if (asset_id == nullptr) {
                throw CmaException("Invalid asset id ptr", -EINVAL);
            }
            if (operation == CMA_LEDGER_OP_FIND || operation == CMA_LEDGER_OP_FIND_OR_CREATE) {
                if (find_asset(*asset_id, &asset_type, token_address, token_id, out_total_supply)) {
                    return;
                }
                if (operation == CMA_LEDGER_OP_FIND) {
                    throw CmaException("Asset not found", CMA_LEDGER_ERROR_ASSET_NOT_FOUND);
                }
            }

            // 2: create asset id map (but no reverse)
            if (operation == CMA_LEDGER_OP_CREATE || operation == CMA_LEDGER_OP_FIND_OR_CREATE) {
                cma_ledger_asset_struct_t new_asset{};
                new_asset.type = CMA_LEDGER_ASSET_TYPE_ID;
                const std::pair<lassid_to_asset_t::iterator, bool> insertion_result =
                    lassid_to_asset.insert({curr_size, new_asset});
                if (!insertion_result.second) {
                    // Key already existed, value was not overwritten
                    // shouldn't be here
                    throw CmaException("Asset ID already exists", CMA_LEDGER_ERROR_INSERTION_ERROR);
                }

                *asset_id = curr_size;
            }
            break;
        }
        case CMA_LEDGER_ASSET_TYPE_TOKEN_ADDRESS: {
            // find by address, create with address (create asset to lassid)

            // 1: look for asset
            if (token_address == nullptr) {
                throw CmaException("Invalid token address ptr", -EINVAL);
            }

            cma_ledger_asset_key_bytes_t asset_key_bytes = {};
            std::span<uint8_t> asset_key_bytes_span(asset_key_bytes);
            std::span<uint8_t> asset_key_bytes_addr_span =
                asset_key_bytes_span.subspan(CMA_LEDGER_ASSET_ARRAY_KEY_ADDRESS_IND, CMA_ABI_ADDRESS_LENGTH);
            asset_key_bytes[CMA_LEDGER_ASSET_ARRAY_KEY_TYPE_IND] = CMA_LEDGER_ASSET_TYPE_TOKEN_ADDRESS;
            std::ignore =
                std::copy_n(std::begin(token_address->data), CMA_ABI_ADDRESS_LENGTH, asset_key_bytes_addr_span.begin());
            cma_ledger_asset_key_t asset_key(asset_key_bytes_span.begin(), asset_key_bytes_span.end());

            if (operation == CMA_LEDGER_OP_FIND || operation == CMA_LEDGER_OP_FIND_OR_CREATE) {
                auto find_result_addr = asset_to_lassid.find(asset_key);
                if (find_result_addr != asset_to_lassid.end()) {
                    if (!find_asset(find_result_addr->second, &asset_type, token_address, token_id, out_total_supply)) {
                        // shouldn't be here
                        throw CmaException("Asset by id not found", CMA_LEDGER_ERROR_ASSET_NOT_FOUND);
                    }
                    if (asset_id != nullptr) {
                        *asset_id = find_result_addr->second;
                    }
                    return;
                }
                if (operation == CMA_LEDGER_OP_FIND) {
                    throw CmaException("Asset not found", CMA_LEDGER_ERROR_ASSET_NOT_FOUND);
                }
            }

            // 2: create asset id map (and reverse token address, no token id)
            if (operation == CMA_LEDGER_OP_CREATE || operation == CMA_LEDGER_OP_FIND_OR_CREATE) {
                std::pair<asset_to_lassid_t::iterator, bool> insertion_result_addr =
                    asset_to_lassid.insert({asset_key, curr_size});
                if (!insertion_result_addr.second) {
                    // Key already existed, value was not overwritten
                    throw CmaException("Asset Key already exists", CMA_LEDGER_ERROR_INSERTION_ERROR);
                }

                cma_ledger_asset_struct_t new_asset{};
                new_asset.type = CMA_LEDGER_ASSET_TYPE_TOKEN_ADDRESS;
                std::ignore = std::copy_n(std::begin(token_address->data), CMA_ABI_ADDRESS_LENGTH,
                    std::begin(new_asset.token_address.data));
                std::pair<lassid_to_asset_t::iterator, bool> insertion_result =
                    lassid_to_asset.insert({curr_size, new_asset});
                if (!insertion_result.second) {
                    // shouldn't be here
                    throw CmaException("Asset ID already exists", CMA_LEDGER_ERROR_INSERTION_ERROR);
                }

                if (asset_id != nullptr) {
                    *asset_id = curr_size;
                }
            }
            break;
        }
        case CMA_LEDGER_ASSET_TYPE_TOKEN_ADDRESS_ID:
        case CMA_LEDGER_ASSET_TYPE_TOKEN_ADDRESS_ID_AMOUNT: {
            // find by address and id, create with address and id (create asset to lassid)

            // 1: look for asset
            if (token_address == nullptr) {
                throw CmaException("Invalid token address ptr", -EINVAL);
            }
            if (token_id == nullptr) {
                throw CmaException("Invalid token id ptr", -EINVAL);
            }

            cma_ledger_asset_key_bytes_t asset_key_bytes = {};
            std::span<uint8_t> asset_key_bytes_span(asset_key_bytes);
            std::span<uint8_t> asset_key_bytes_addr_span =
                asset_key_bytes_span.subspan(CMA_LEDGER_ASSET_ARRAY_KEY_ADDRESS_IND, CMA_ABI_ADDRESS_LENGTH);
            std::span<uint8_t> asset_key_bytes_id_span =
                asset_key_bytes_span.subspan(CMA_LEDGER_ASSET_ARRAY_KEY_ID_IND, CMA_ABI_ID_LENGTH);
            asset_key_bytes[CMA_LEDGER_ASSET_ARRAY_KEY_TYPE_IND] = CMA_LEDGER_ASSET_TYPE_TOKEN_ADDRESS_ID;
            std::ignore =
                std::copy_n(std::begin(token_address->data), CMA_ABI_ADDRESS_LENGTH, asset_key_bytes_addr_span.begin());
            std::ignore = std::copy_n(std::begin(token_id->data), CMA_ABI_ID_LENGTH, asset_key_bytes_id_span.begin());
            cma_ledger_asset_key_t asset_key(asset_key_bytes_span.begin(), asset_key_bytes_span.end());

            if (operation == CMA_LEDGER_OP_FIND || operation == CMA_LEDGER_OP_FIND_OR_CREATE) {
                auto find_result_addr = asset_to_lassid.find(asset_key);
                if (find_result_addr != asset_to_lassid.end()) {
                    if (!find_asset(find_result_addr->second, &asset_type, token_address, token_id, out_total_supply)) {
                        // shouldn't be here
                        throw CmaException("Asset by id not found", CMA_LEDGER_ERROR_ASSET_NOT_FOUND);
                    }
                    if (asset_id != nullptr) {
                        *asset_id = find_result_addr->second;
                    }
                    return;
                }
                if (operation == CMA_LEDGER_OP_FIND) {
                    throw CmaException("Asset not found", CMA_LEDGER_ERROR_ASSET_NOT_FOUND);
                }
            }

            // 2: create asset id map (and reverse token address, token id)
            if (operation == CMA_LEDGER_OP_CREATE || operation == CMA_LEDGER_OP_FIND_OR_CREATE) {
                std::pair<asset_to_lassid_t::iterator, bool> insertion_result_addr =
                    asset_to_lassid.insert({asset_key, curr_size});
                if (!insertion_result_addr.second) {
                    // Key already existed, value was not overwritten
                    throw CmaException("Asset Key already exists", CMA_LEDGER_ERROR_INSERTION_ERROR);
                }

                cma_ledger_asset_struct_t new_asset{};
                new_asset.type = asset_type;
                std::ignore = std::copy_n(std::begin(token_address->data), CMA_ABI_ADDRESS_LENGTH,
                    std::begin(new_asset.token_address.data));
                std::ignore =
                    std::copy_n(std::begin(token_id->data), CMA_ABI_ID_LENGTH, std::begin(new_asset.token_id.data));
                std::pair<lassid_to_asset_t::iterator, bool> insertion_result =
                    lassid_to_asset.insert({curr_size, new_asset});
                if (!insertion_result.second) {
                    // shouldn't be here
                    throw CmaException("Asset ID already exists", CMA_LEDGER_ERROR_INSERTION_ERROR);
                }

                if (asset_id != nullptr) {
                    *asset_id = curr_size;
                }
            }
            break;
        }
        default:
            throw CmaException("Invalid asset type", -EINVAL);
    }
}

auto cma_ledger_basic::get_account_count() -> size_t {
    return laccid_to_account.size();
}

auto cma_ledger_basic::find_account(cma_ledger_account_id_t account_id, cma_ledger_account_t *account, size_t *)
    -> bool {
    auto find_result = laccid_to_account.find(account_id);
    if (find_result == laccid_to_account.end()) {
        return false;
    }

    // asset found
    if (account != nullptr) {
        account->type = find_result->second.type;
        std::ignore = std::copy_n(std::begin(find_result->second.account_id.data), CMA_ABI_ID_LENGTH,
            std::begin(account->account_id.data));
    }
    return true;
}

void cma_ledger_basic::retrieve_account(cma_ledger_account_id_t *account_id, cma_ledger_account_t *account,
    const void *addr_accid, size_t *, cma_ledger_account_type_t &account_type,
    cma_ledger_retrieve_operation_t operation) {
    const size_t curr_size = get_account_count();

    switch (account_type) {
        case CMA_LEDGER_ACCOUNT_TYPE_ID: {
            // find by id, create with no account (don't create account to laccid)
            // ignores type in account struct

            // 1: look for account_id
            if (account_id == nullptr) {
                throw CmaException("Invalid account id ptr", -EINVAL);
            }
            if (operation == CMA_LEDGER_OP_FIND || operation == CMA_LEDGER_OP_FIND_OR_CREATE) {
                if (cma_ledger_basic::find_account(*account_id, account, nullptr)) {
                    if (account != nullptr) {
                        account_type = account->type;
                    }
                    return;
                }
                if (operation == CMA_LEDGER_OP_FIND) {
                    throw CmaException("Account not found", CMA_LEDGER_ERROR_ACCOUNT_NOT_FOUND);
                }
            }

            // 2: create account id map (but no reverse)
            if (operation == CMA_LEDGER_OP_CREATE || operation == CMA_LEDGER_OP_FIND_OR_CREATE) {
                cma_ledger_account_t new_account{};
                new_account.type = CMA_LEDGER_ACCOUNT_TYPE_ID;
                std::pair<laccid_to_account_t::iterator, bool> insertion_result =
                    laccid_to_account.insert({curr_size, new_account});
                if (!insertion_result.second) {
                    // shouldn't be here
                    throw CmaException("Account ID already exists", CMA_LEDGER_ERROR_INSERTION_ERROR);
                }

                *account_id = curr_size;
            }
            break;
        }
        case CMA_LEDGER_ACCOUNT_TYPE_WALLET_ADDRESS:
        case CMA_LEDGER_ACCOUNT_TYPE_ACCOUNT_ID: {
            // find by wallet address, create with address (create account to laccid)

            cma_ledger_account_type_t account_type_local = account_type;
            cma_ledger_account_t account_local;
            if (addr_accid != nullptr) {
                const uint8_t *addr_accid_ptr = static_cast<const uint8_t *>(addr_accid);
                if (account_type_local == CMA_LEDGER_ACCOUNT_TYPE_ACCOUNT_ID &&
                    start_with_zeros(addr_accid_ptr, CMA_ABI_ID_LENGTH - CMA_ABI_ADDRESS_LENGTH)) {
                    account_type_local = CMA_LEDGER_ACCOUNT_TYPE_WALLET_ADDRESS;
                    addr_accid_ptr += CMA_ABI_ID_LENGTH - CMA_ABI_ADDRESS_LENGTH;
                }

                if (account_type_local == CMA_LEDGER_ACCOUNT_TYPE_WALLET_ADDRESS) {
                    std::ignore = std::copy_n(addr_accid_ptr, CMA_ABI_ADDRESS_LENGTH,
                        static_cast<uint8_t *>(account_local.address.data));
                } else if (account_type_local == CMA_LEDGER_ACCOUNT_TYPE_ACCOUNT_ID) {
                    std::ignore = std::copy_n(addr_accid_ptr, CMA_ABI_ID_LENGTH,
                        static_cast<uint8_t *>(account_local.account_id.data));
                }
            } else {
                if (account == nullptr) {
                    throw CmaException("Invalid account ptr", -EINVAL);
                }
                std::ignore = std::copy_n(std::begin(account->account_id.data), CMA_ABI_ID_LENGTH,
                    std::begin(account_local.account_id.data));
            }

            // 1: look for account
            // when using address ensure that fix bytes are zeroed
            if (account_type_local == CMA_LEDGER_ACCOUNT_TYPE_WALLET_ADDRESS) {
                memset(account_local.fix, 0, CMA_ABI_ID_LENGTH - CMA_ABI_ADDRESS_LENGTH);
            }
            cma_ledger_account_key_t account_key(reinterpret_cast<const char *>(account_local.account_id.data),
                CMA_ABI_ID_LENGTH);

            if (operation == CMA_LEDGER_OP_FIND || operation == CMA_LEDGER_OP_FIND_OR_CREATE) {
                auto find_result_acc = account_to_laccid.find(account_key);
                if (find_result_acc != account_to_laccid.end()) {
                    if (!cma_ledger_basic::find_account(find_result_acc->second, &account_local, nullptr)) {
                        // shouldn't be here
                        throw CmaException("Account by id not found", CMA_LEDGER_ERROR_ACCOUNT_NOT_FOUND);
                    }
                    if (account_id != nullptr) {
                        *account_id = find_result_acc->second;
                    }
                    if (account != nullptr) {
                        account->type = account_local.type;
                        account_type = account_local.type;
                        std::ignore = std::copy_n(std::begin(account_local.account_id.data), CMA_ABI_ID_LENGTH,
                            std::begin(account->account_id.data));
                    }
                    return;
                }
                if (operation == CMA_LEDGER_OP_FIND) {
                    throw CmaException("Account not found", CMA_LEDGER_ERROR_ACCOUNT_NOT_FOUND);
                }
            }

            // 2: create account id map (and reverse account)
            if (operation == CMA_LEDGER_OP_CREATE || operation == CMA_LEDGER_OP_FIND_OR_CREATE) {
                std::pair<account_to_laccid_t::iterator, bool> insertion_result_acc =
                    account_to_laccid.insert({account_key, curr_size});
                if (!insertion_result_acc.second) {
                    // Key already existed, value was not overwritten
                    throw CmaException("Account Key already exists", CMA_LEDGER_ERROR_INSERTION_ERROR);
                }

                account_local.type = account_type_local; // set correct type
                std::pair<laccid_to_account_t::iterator, bool> insertion_result =
                    laccid_to_account.insert({curr_size, account_local});
                if (!insertion_result.second) {
                    // shouldn't be here
                    throw CmaException("Account ID already exists", CMA_LEDGER_ERROR_INSERTION_ERROR);
                }

                if (account_id != nullptr) {
                    *account_id = curr_size;
                }
                if (account != nullptr) {
                    account->type = account_local.type;
                    std::ignore = std::copy_n(std::begin(account_local.account_id.data), CMA_ABI_ID_LENGTH,
                        std::begin(account->account_id.data));
                }
                account_type = account_type_local;
            }
            break;
        }
        default:
            throw CmaException("Invalid asset type", -EINVAL);
    }
}

void cma_ledger_basic::get_account_asset_balance(cma_ledger_asset_id_t asset_id, cma_ledger_account_id_t account_id,
    cma_amount_t *balance, cma_ledger_account_balance_info_t *account_balance_info) {
    auto find_result = account_asset_balance.find({asset_id, account_id});

    if (account_balance_info != nullptr) {
        throw CmaException("Account balance not available", -CMA_LEDGER_ERROR_BALANCE_NOT_FOUND);
    }
    if (balance != nullptr) {
        if (find_result == account_asset_balance.end()) {
            std::fill_n(std::begin(balance->data), CMA_ABI_U256_LENGTH, (uint8_t) 0);
            return;
        }
        std::ignore = std::copy_n(std::begin(find_result->second.data), CMA_ABI_U256_LENGTH, std::begin(balance->data));
    }
}

void cma_ledger_basic::set_account_asset_balance(cma_ledger_asset_id_t asset_id, cma_ledger_account_id_t account_id,
    const cma_amount_t &balance) {
    auto find_result = account_asset_balance.find({asset_id, account_id});
    if (find_result == account_asset_balance.end()) {
        // create new entry
        account_asset_balance.insert({{asset_id, account_id}, balance});
        return;
    }

    std::ignore = std::copy_n(balance.data, CMA_ABI_U256_LENGTH, std::begin(find_result->second.data));
}

// cma_ledger_basic uses the shared cma_ledger_base::deposit/withdraw/transfer (flush() is a no-op).

/*
 * Ledger File Impl
 */

static constexpr size_t INIT_ACCOUNTS_CAPACITY = 256; //< Initial capacity for accounts map.
static constexpr size_t INIT_ASSETS_CAPACITY = 32;    //< Initial capacity for assets map.
static constexpr size_t HINT_ASSETS_PER_ACCOUNT = 8;  //< Average of positions for an account.
static constexpr size_t INIT_BALANCE = HINT_ASSETS_PER_ACCOUNT * INIT_ACCOUNTS_CAPACITY;
// static constexpr size_t MAX_ACCOUNTS = 16UL * 1024;           //< Maximum number of accounts.
// static constexpr size_t MAX_ASSETS = 256UL;             //< Maximum number of assets.
// static constexpr size_t MAX_MEMORY_SIZE = 32UL * 1024 * 1024; //< Ledger state maximum memory usage.

auto cma_ledger_memory::estimate_required_size(size_t n_accounts, size_t n_assets, size_t n_balances) -> size_t {
    // printf("estimate_required_size - n_accounts: %zu - n_assets: %zu - n_balances: %zu\n",
    //     n_accounts, n_assets, n_balances);
    // printf("  void_allocator: %zu\n", sizeof(interprocess::void_allocator));
    // printf("  lassid_to_asset_t: %zu\n", sizeof(lassid_to_asset_t));
    // printf("  asset_to_lassid_t: %zu\n", sizeof(asset_to_lassid_t));
    // printf("  cma_ledger_asset_id_t: %zu (%zu * 2)\n", sizeof(cma_ledger_asset_id_t),
    // n_assets*sizeof(cma_ledger_asset_id_t)); printf("  cma_ledger_asset_struct_t: %zu (%zu)\n",
    // sizeof(cma_ledger_asset_struct_t), n_assets*sizeof(cma_ledger_asset_struct_t)); printf("
    // cma_ledger_asset_key_bytes_t: %zu (%zu)\n", sizeof(cma_ledger_asset_key_bytes_t),
    // n_assets*sizeof(cma_ledger_asset_key_bytes_t)); printf("  laccid_to_account_t: %zu\n",
    // sizeof(laccid_to_account_t)); printf("  account_to_laccid_t: %zu\n", sizeof(account_to_laccid_t)); printf("
    // cma_ledger_account_id_t: %zu (%zu * 2)\n", sizeof(cma_ledger_account_id_t),
    // n_accounts*sizeof(cma_ledger_account_id_t)); printf("  cma_ledger_account_struct_t: %zu (%zu)\n",
    // sizeof(cma_ledger_account_struct_t), n_accounts*sizeof(cma_ledger_account_struct_t)); printf("
    // cma_ledger_account_key_bytes_t: %zu (%zu)\n", sizeof(cma_ledger_account_key_bytes_t),
    // n_accounts*sizeof(cma_ledger_account_key_bytes_t));

    // printf("  account_asset_map_t: %zu\n", sizeof(account_asset_map_t));
    // printf("  cma_map_key_t: %zu (%zu)\n", sizeof(cma_map_key_t), n_balances*sizeof(cma_map_key_t));
    // printf("  cma_balance_t: %zu (%zu)\n", sizeof(cma_balance_t), n_balances*sizeof(cma_balance_t));
    // printf("  cma_ledger_account_balance_t: %zu (%zu)\n", sizeof(cma_ledger_account_balance_t),
    // n_balances*sizeof(cma_ledger_account_balance_t)); printf("  cma_map_key_t: %zu (%zu * 2)\n",
    // sizeof(cma_map_key_t), n_balances*sizeof(cma_map_key_t));

    // Per-element heap costs (compile-time constants); same groupings as before. The running total
    // is accumulated with overflow-checked size_t arithmetic so an oversized count throws instead of
    // wrapping to a small (and dangerously undersized) value. The numeric result is unchanged:
    //   (base + n_assets*per_asset + n_accounts*per_account + n_balances*per_balance) * 5 / 4 + MIN.
    constexpr size_t per_asset = sizeof(cma_ledger_asset_id_t) + sizeof(cma_ledger_asset_struct_t) +
        sizeof(cma_ledger_asset_key_bytes_t) + sizeof(cma_ledger_asset_id_t);
    constexpr size_t per_account = sizeof(cma_ledger_account_id_t) + sizeof(cma_ledger_account_struct_t) +
        sizeof(cma_ledger_account_key_bytes_t) + sizeof(cma_ledger_account_id_t);
    constexpr size_t per_balance = sizeof(cma_map_key_t) + sizeof(cma_balance_t) +
        sizeof(cma_ledger_account_balance_t) + // sizeof(cma_ledger_account_virtual_balance_t)
        sizeof(cma_map_key_t) + sizeof(cma_map_key_t); // last keys lists
    constexpr size_t base_bytes = sizeof(interprocess::void_allocator) + sizeof(lassid_to_asset_t) +
        sizeof(asset_to_lassid_t) + sizeof(laccid_to_account_t) + sizeof(account_to_laccid_t) +
        sizeof(account_asset_map_t) + 3 * sizeof(cma_ledger_asset_id_t) + sizeof(bool);

    size_t total = base_bytes;
    size_t term = 0;
    // The footer (MappedState::FOOTER_RESERVE) fits within the CMA_LEDGER_MIN_MEM_LENGTH slack added below.
    const bool ok = checked_mul(n_assets, per_asset, term) && checked_add(total, term, total) &&
        checked_mul(n_accounts, per_account, term) && checked_add(total, term, total) &&
        checked_mul(n_balances, per_balance, term) && checked_add(total, term, total) &&
        checked_mul(total, 5, total); // security factor (numerator; integer /4 applied below)
    if (!ok || !checked_add(total / 4, CMA_LEDGER_MIN_MEM_LENGTH, total)) {
        throw CmaException("estimate_required_size size overflow", -EOVERFLOW);
    }
    return total;
}

cma_ledger_memory::cma_ledger_memory(const char *memory_file_name, size_t offset, size_t mem_length, size_t n_accounts,
    size_t n_assets, size_t n_balances) :
    max_accounts(n_accounts),
    max_assets(n_assets),
    max_balances(n_balances),
    mem_offset(offset),
    m_state(memory_file_name, offset, mem_length,
        checked_prefix_bytes(n_balances, sizeof(cma_ledger_account_balance_t))),
    balances{reinterpret_cast<cma_ledger_account_balance_t *>(m_state.static_memory())},
    m_memory(m_state.managed()),
    m_allocator(*m_memory.find_or_construct<interprocess::void_allocator>(interprocess::unique_instance)(
        m_memory.get_segment_manager())),
    virtual_balances{*m_memory.find_or_construct<virtual_balance_list_t>(
        interprocess::unique_instance)(0, m_memory.get_segment_manager())},
    lassid_to_asset{*m_memory.find_or_construct<lassid_to_asset_t>(
        interprocess::unique_instance)(INIT_ASSETS_CAPACITY, m_memory.get_segment_manager())},
    asset_to_lassid{*m_memory.find_or_construct<asset_to_lassid_t>(
        interprocess::unique_instance)(INIT_ASSETS_CAPACITY, m_memory.get_segment_manager())},
    laccid_to_account{*m_memory.find_or_construct<laccid_to_account_t>(
        interprocess::unique_instance)(INIT_ACCOUNTS_CAPACITY, m_memory.get_segment_manager())},
    account_to_laccid{*m_memory.find_or_construct<account_to_laccid_t>(
        interprocess::unique_instance)(INIT_ACCOUNTS_CAPACITY, m_memory.get_segment_manager())},
    account_asset_balance{*m_memory.find_or_construct<account_asset_map_t>(
        interprocess::unique_instance)(INIT_BALANCE, m_memory.get_segment_manager())},
    last_balances{*m_memory.find_or_construct<balance_key_list_t>("last_balances")(0, m_memory.get_segment_manager())},
    last_virtual_balances{
        *m_memory.find_or_construct<balance_key_list_t>("last_virtual_balances")(0, m_memory.get_segment_manager())},
    next_asset_id{*m_memory.find_or_construct<cma_ledger_asset_id_t>("next_asset_id")(0)},
    next_account_id{*m_memory.find_or_construct<cma_ledger_account_id_t>("next_account_id")(0)},
    base_asset_id{*m_memory.find_or_construct<cma_ledger_asset_id_t>("base_asset_id")(0)},
    base_asset_id_defined{*m_memory.find_or_construct<bool>("base_asset_id_defined")(false)} {
    size_t required_size = cma_ledger_memory::estimate_required_size(max_accounts, max_assets, max_balances);
    if (required_size > mem_length) {
        throw CmaException("Mem length too small", -ENOBUFS);
    }
    virtual_balances.reserve(INIT_BALANCE);
    last_balances.reserve(INIT_BALANCE);
    last_virtual_balances.reserve(INIT_BALANCE);
}

cma_ledger_memory::cma_ledger_memory(void *mem_ptr, size_t mem_length, size_t n_accounts, size_t n_assets,
    size_t n_balances) :
    max_accounts(n_accounts),
    max_assets(n_assets),
    max_balances(n_balances),
    mem_offset(0),
    m_state(mem_ptr, mem_length, checked_prefix_bytes(n_balances, sizeof(cma_ledger_account_balance_t))),
    balances{reinterpret_cast<cma_ledger_account_balance_t *>(m_state.static_memory())},
    m_memory(m_state.managed()),
    m_allocator(*m_memory.find_or_construct<interprocess::void_allocator>(interprocess::unique_instance)(
        m_memory.get_segment_manager())),
    virtual_balances{*m_memory.find_or_construct<virtual_balance_list_t>(
        interprocess::unique_instance)(0, m_memory.get_segment_manager())},
    lassid_to_asset{*m_memory.find_or_construct<lassid_to_asset_t>(
        interprocess::unique_instance)(INIT_ASSETS_CAPACITY, m_memory.get_segment_manager())},
    asset_to_lassid{*m_memory.find_or_construct<asset_to_lassid_t>(
        interprocess::unique_instance)(INIT_ASSETS_CAPACITY, m_memory.get_segment_manager())},
    laccid_to_account{*m_memory.find_or_construct<laccid_to_account_t>(
        interprocess::unique_instance)(INIT_ACCOUNTS_CAPACITY, m_memory.get_segment_manager())},
    account_to_laccid{*m_memory.find_or_construct<account_to_laccid_t>(
        interprocess::unique_instance)(INIT_ACCOUNTS_CAPACITY, m_memory.get_segment_manager())},
    account_asset_balance{*m_memory.find_or_construct<account_asset_map_t>(
        interprocess::unique_instance)(INIT_BALANCE, m_memory.get_segment_manager())},
    last_balances{*m_memory.find_or_construct<balance_key_list_t>("last_balances")(0, m_memory.get_segment_manager())},
    last_virtual_balances{
        *m_memory.find_or_construct<balance_key_list_t>("last_virtual_balances")(0, m_memory.get_segment_manager())},
    next_asset_id{*m_memory.find_or_construct<cma_ledger_asset_id_t>("next_asset_id")(0)},
    next_account_id{*m_memory.find_or_construct<cma_ledger_account_id_t>("next_account_id")(0)},
    base_asset_id{*m_memory.find_or_construct<cma_ledger_asset_id_t>("base_asset_id")(0)},
    base_asset_id_defined{*m_memory.find_or_construct<bool>("base_asset_id_defined")(false)} {
    size_t required_size = cma_ledger_memory::estimate_required_size(max_accounts, max_assets, max_balances);
    if (required_size > mem_length) {
        throw CmaException("Mem length too small", -ENOBUFS);
    }
    virtual_balances.reserve(INIT_BALANCE);
    last_balances.reserve(INIT_BALANCE);
    last_virtual_balances.reserve(INIT_BALANCE);
}

void cma_ledger_memory::flush() {
    m_state.sync();
}

void cma_ledger_memory::clear() {
    for (size_t i = 0; i < last_balances.size(); ++i) {
        std::ignore =
            std::fill_n(reinterpret_cast<uint8_t *>(&balances[i]), sizeof(cma_ledger_account_balance_t), (uint8_t) 0);
    }
    virtual_balances.clear();
    last_balances.clear();
    last_virtual_balances.clear();
    account_to_laccid.clear();
    laccid_to_account.clear();
    asset_to_lassid.clear();
    lassid_to_asset.clear();
    account_asset_balance.clear();
    flush();
}

auto cma_ledger_memory::get_asset_count() -> size_t {
    return lassid_to_asset.size();
}

auto cma_ledger_memory::find_asset(cma_ledger_asset_id_t asset_id, cma_ledger_asset_type_t *asset_type,
    cma_token_address_t *token_address, cma_token_id_t *token_id, cma_amount_t *supply) -> bool {
    const auto find_result = lassid_to_asset.find(asset_id);
    if (find_result == lassid_to_asset.end()) {
        return false;
    }

    if (asset_type != nullptr) {
        *asset_type = find_result->second.type;
    }

    // asset found
    switch (find_result->second.type) {
        case CMA_LEDGER_ASSET_TYPE_ID:
        case CMA_LEDGER_ASSET_TYPE_BASE:
            break;
        case CMA_LEDGER_ASSET_TYPE_TOKEN_ADDRESS:
            if (token_address != nullptr) {
                std::ignore = std::copy_n(std::begin(find_result->second.token_address.data), CMA_ABI_ADDRESS_LENGTH,
                    std::begin(token_address->data));
            }
            break;
        case CMA_LEDGER_ASSET_TYPE_TOKEN_ADDRESS_ID:
        case CMA_LEDGER_ASSET_TYPE_TOKEN_ADDRESS_ID_AMOUNT:
            if (token_address != nullptr) {
                std::ignore = std::copy_n(std::begin(find_result->second.token_address.data), CMA_ABI_ADDRESS_LENGTH,
                    std::begin(token_address->data));
            }
            if (token_id != nullptr) {
                std::ignore = std::copy_n(std::begin(find_result->second.token_id.data), CMA_ABI_ID_LENGTH,
                    std::begin(token_id->data));
            }
            break;
        default:
            // shouldn't be here (wrongly added to map)
            throw CmaException("Invalid asset type", -EINVAL);
    }
    if (supply != nullptr) {
        std::ignore =
            std::copy_n(std::begin(find_result->second.supply.data), CMA_ABI_U256_LENGTH, std::begin(supply->data));
    }
    return true;
}

auto cma_ledger_memory::remove_asset(cma_ledger_asset_id_t asset_id) -> void {
    const auto find_result = lassid_to_asset.find(asset_id);
    if (find_result == lassid_to_asset.end()) {
        throw CmaException("Couldn't find asset to remove", CMA_LEDGER_ERROR_ASSET_NOT_FOUND);
    }
    if (!is_zero(find_result->second.supply)) {
        throw CmaException("Asset still have supply", CMA_LEDGER_ERROR_ASSET_SUPPLY);
    }
    switch (find_result->second.type) {
        case CMA_LEDGER_ASSET_TYPE_ID: {
            break;
        }
        case CMA_LEDGER_ASSET_TYPE_BASE: {
            base_asset_id_defined = false;
            break;
        }
        case CMA_LEDGER_ASSET_TYPE_TOKEN_ADDRESS: {
            cma_ledger_asset_key_bytes_t asset_key = {0};
            std::span<uint8_t> asset_key_bytes_span(asset_key);
            std::span<uint8_t> asset_key_bytes_addr_span =
                asset_key_bytes_span.subspan(CMA_LEDGER_ASSET_ARRAY_KEY_ADDRESS_IND, CMA_ABI_ADDRESS_LENGTH);
            asset_key[CMA_LEDGER_ASSET_ARRAY_KEY_TYPE_IND] = CMA_LEDGER_ASSET_TYPE_TOKEN_ADDRESS;
            std::ignore = std::copy_n(std::begin(find_result->second.token_address.data), CMA_ABI_ADDRESS_LENGTH,
                asset_key_bytes_addr_span.begin());
            if (asset_to_lassid.erase(asset_key) == 0) {
                throw CmaException("Coundn't erase asset key map", CMA_LEDGER_ERROR_REMOVE);
            }
            break;
        }
        case CMA_LEDGER_ASSET_TYPE_TOKEN_ADDRESS_ID:
        case CMA_LEDGER_ASSET_TYPE_TOKEN_ADDRESS_ID_AMOUNT: {
            cma_ledger_asset_key_bytes_t asset_key = {0};
            std::span<uint8_t> asset_key_bytes_span(asset_key);
            std::span<uint8_t> asset_key_bytes_addr_span =
                asset_key_bytes_span.subspan(CMA_LEDGER_ASSET_ARRAY_KEY_ADDRESS_IND, CMA_ABI_ADDRESS_LENGTH);
            std::span<uint8_t> asset_key_bytes_id_span =
                asset_key_bytes_span.subspan(CMA_LEDGER_ASSET_ARRAY_KEY_ID_IND, CMA_ABI_ID_LENGTH);
            asset_key[CMA_LEDGER_ASSET_ARRAY_KEY_TYPE_IND] = CMA_LEDGER_ASSET_TYPE_TOKEN_ADDRESS_ID;
            std::ignore = std::copy_n(std::begin(find_result->second.token_address.data), CMA_ABI_ADDRESS_LENGTH,
                asset_key_bytes_addr_span.begin());
            std::ignore = std::copy_n(std::begin(find_result->second.token_id.data), CMA_ABI_ID_LENGTH,
                asset_key_bytes_id_span.begin());
            if (asset_to_lassid.erase(asset_key) == 0) {
                throw CmaException("Coundn't erase asset key map", CMA_LEDGER_ERROR_REMOVE);
            }
            break;
        }
        default: {
            // shouldn't be here (wrongly added to map)
            throw CmaException("Invalid asset type", -EINVAL);
        }
    }

    if (lassid_to_asset.erase(asset_id) == 0) {
        throw CmaException("Coundn't erase asset id map", CMA_LEDGER_ERROR_REMOVE);
    }
}

void cma_ledger_memory::set_asset_supply(cma_ledger_asset_id_t asset_id, cma_amount_t &supply) {
    auto find_result = lassid_to_asset.find(asset_id);
    if (find_result == lassid_to_asset.end()) {
        throw CmaException("Asset by id not found", CMA_LEDGER_ERROR_ASSET_NOT_FOUND);
    }

    std::ignore =
        std::copy_n(std::begin(supply.data), CMA_ABI_U256_LENGTH, std::begin(find_result->second.supply.data));
}

void cma_ledger_memory::retrieve_asset(cma_ledger_asset_id_t *asset_id, cma_token_address_t *token_address,
    cma_token_id_t *token_id, cma_amount_t *out_total_supply, cma_ledger_asset_type_t &asset_type,
    cma_ledger_retrieve_operation_t operation) {

    switch (asset_type) {
        case CMA_LEDGER_ASSET_TYPE_ID:
        case CMA_LEDGER_ASSET_TYPE_BASE: {
            // find by id, create with no address and id (don't create asset to lassid)

            // 1: look for asset
            if (asset_id == nullptr) {
                throw CmaException("Invalid asset id ptr", -EINVAL);
            }
            if (operation == CMA_LEDGER_OP_FIND || operation == CMA_LEDGER_OP_FIND_OR_CREATE ||
                operation == CMA_LEDGER_OP_FIND_AND_REMOVE) {

                if (operation == CMA_LEDGER_OP_FIND && asset_type == CMA_LEDGER_ASSET_TYPE_BASE &&
                    base_asset_id_defined) {
                    *asset_id = base_asset_id;
                }
                if (find_asset(*asset_id, &asset_type, token_address, token_id, out_total_supply)) {
                    if (operation == CMA_LEDGER_OP_FIND_AND_REMOVE) {
                        remove_asset(*asset_id);
                    }
                    return;
                }
                if (operation == CMA_LEDGER_OP_FIND || operation == CMA_LEDGER_OP_FIND_AND_REMOVE) {
                    throw CmaException("Asset not found", CMA_LEDGER_ERROR_ASSET_NOT_FOUND);
                }
            }

            // 2: create asset id map (but no reverse)
            if (operation == CMA_LEDGER_OP_CREATE || operation == CMA_LEDGER_OP_FIND_OR_CREATE) {
                if (next_asset_id >= max_assets) {
                    throw CmaException("Max assets reached", CMA_LEDGER_ERROR_MAX_ASSETS_REACHED);
                }
                if (asset_type == CMA_LEDGER_ASSET_TYPE_BASE && base_asset_id_defined) {
                    throw CmaException("Base asset already inserted", CMA_LEDGER_ERROR_INSERTION_ERROR);
                }
                cma_ledger_asset_struct_t new_asset{};
                new_asset.type = asset_type;
                const std::pair<lassid_to_asset_t::iterator, bool> insertion_result =
                    lassid_to_asset.insert({next_asset_id, new_asset});
                if (!insertion_result.second) {
                    // Key already existed, value was not overwritten
                    // shouldn't be here
                    throw CmaException("Asset ID already exists", CMA_LEDGER_ERROR_INSERTION_ERROR);
                }

                *asset_id = next_asset_id;
                if (asset_type == CMA_LEDGER_ASSET_TYPE_BASE && !base_asset_id_defined) {
                    base_asset_id = *asset_id;
                    base_asset_id_defined = true;
                }
                next_asset_id++;
            }
            break;
        }
        case CMA_LEDGER_ASSET_TYPE_TOKEN_ADDRESS: {
            // find by address, create with address (create asset to lassid)

            // 1: look for asset
            if (token_address == nullptr) {
                throw CmaException("Invalid token address ptr", -EINVAL);
            }

            cma_ledger_asset_key_bytes_t asset_key = {};
            std::span<uint8_t> asset_key_bytes_span(asset_key);
            std::span<uint8_t> asset_key_bytes_addr_span =
                asset_key_bytes_span.subspan(CMA_LEDGER_ASSET_ARRAY_KEY_ADDRESS_IND, CMA_ABI_ADDRESS_LENGTH);
            asset_key[CMA_LEDGER_ASSET_ARRAY_KEY_TYPE_IND] = CMA_LEDGER_ASSET_TYPE_TOKEN_ADDRESS;
            std::ignore =
                std::copy_n(std::begin(token_address->data), CMA_ABI_ADDRESS_LENGTH, asset_key_bytes_addr_span.begin());

            if (operation == CMA_LEDGER_OP_FIND || operation == CMA_LEDGER_OP_FIND_OR_CREATE ||
                operation == CMA_LEDGER_OP_FIND_AND_REMOVE) {
                auto find_result_addr = asset_to_lassid.find(asset_key);
                if (find_result_addr != asset_to_lassid.end()) {
                    if (!find_asset(find_result_addr->second, &asset_type, token_address, token_id, out_total_supply)) {
                        // shouldn't be here
                        throw CmaException("Asset by id not found", CMA_LEDGER_ERROR_ASSET_NOT_FOUND);
                    }
                    if (asset_id != nullptr) {
                        *asset_id = find_result_addr->second;
                    }
                    if (operation == CMA_LEDGER_OP_FIND_AND_REMOVE) {
                        remove_asset(find_result_addr->second);
                    }
                    return;
                }
                if (operation == CMA_LEDGER_OP_FIND || operation == CMA_LEDGER_OP_FIND_AND_REMOVE) {
                    throw CmaException("Asset not found", CMA_LEDGER_ERROR_ASSET_NOT_FOUND);
                }
            }

            // 2: create asset id map (and reverse token address, no token id)
            if (operation == CMA_LEDGER_OP_CREATE || operation == CMA_LEDGER_OP_FIND_OR_CREATE) {
                if (next_asset_id >= max_assets) {
                    throw CmaException("Max assets reached", CMA_LEDGER_ERROR_MAX_ASSETS_REACHED);
                }
                std::pair<asset_to_lassid_t::iterator, bool> insertion_result_addr =
                    asset_to_lassid.insert({asset_key, next_asset_id});
                if (!insertion_result_addr.second) {
                    // Key already existed, value was not overwritten
                    throw CmaException("Asset Key already exists", CMA_LEDGER_ERROR_INSERTION_ERROR);
                }

                cma_ledger_asset_struct_t new_asset{};
                new_asset.type = asset_type;
                std::ignore = std::copy_n(std::begin(token_address->data), CMA_ABI_ADDRESS_LENGTH,
                    std::begin(new_asset.token_address.data));
                std::pair<lassid_to_asset_t::iterator, bool> insertion_result =
                    lassid_to_asset.insert({next_asset_id, new_asset});
                if (!insertion_result.second) {
                    // shouldn't be here
                    throw CmaException("Asset ID already exists", CMA_LEDGER_ERROR_INSERTION_ERROR);
                }

                if (asset_id != nullptr) {
                    *asset_id = next_asset_id;
                }
                next_asset_id++;
            }
            break;
        }
        case CMA_LEDGER_ASSET_TYPE_TOKEN_ADDRESS_ID:
        case CMA_LEDGER_ASSET_TYPE_TOKEN_ADDRESS_ID_AMOUNT: {
            // find by address and id, create with address and id (create asset to lassid)

            // 1: look for asset
            if (token_address == nullptr) {
                throw CmaException("Invalid token address ptr", -EINVAL);
            }
            if (token_id == nullptr) {
                throw CmaException("Invalid token id ptr", -EINVAL);
            }

            cma_ledger_asset_key_bytes_t asset_key = {};
            std::span<uint8_t> asset_key_bytes_span(asset_key);
            std::span<uint8_t> asset_key_bytes_addr_span =
                asset_key_bytes_span.subspan(CMA_LEDGER_ASSET_ARRAY_KEY_ADDRESS_IND, CMA_ABI_ADDRESS_LENGTH);
            std::span<uint8_t> asset_key_bytes_id_span =
                asset_key_bytes_span.subspan(CMA_LEDGER_ASSET_ARRAY_KEY_ID_IND, CMA_ABI_ID_LENGTH);
            asset_key[CMA_LEDGER_ASSET_ARRAY_KEY_TYPE_IND] = CMA_LEDGER_ASSET_TYPE_TOKEN_ADDRESS_ID;
            std::ignore =
                std::copy_n(std::begin(token_address->data), CMA_ABI_ADDRESS_LENGTH, asset_key_bytes_addr_span.begin());
            std::ignore = std::copy_n(std::begin(token_id->data), CMA_ABI_ID_LENGTH, asset_key_bytes_id_span.begin());

            if (operation == CMA_LEDGER_OP_FIND || operation == CMA_LEDGER_OP_FIND_OR_CREATE ||
                operation == CMA_LEDGER_OP_FIND_AND_REMOVE) {
                auto find_result_addr = asset_to_lassid.find(asset_key);
                if (find_result_addr != asset_to_lassid.end()) {
                    if (!find_asset(find_result_addr->second, &asset_type, token_address, token_id, out_total_supply)) {
                        // shouldn't be here
                        throw CmaException("Asset by id not found", CMA_LEDGER_ERROR_ASSET_NOT_FOUND);
                    }
                    if (asset_id != nullptr) {
                        *asset_id = find_result_addr->second;
                    }
                    if (operation == CMA_LEDGER_OP_FIND_AND_REMOVE) {
                        remove_asset(find_result_addr->second);
                    }
                    return;
                }
                if (operation == CMA_LEDGER_OP_FIND || operation == CMA_LEDGER_OP_FIND_AND_REMOVE) {
                    throw CmaException("Asset not found", CMA_LEDGER_ERROR_ASSET_NOT_FOUND);
                }
            }

            // 2: create asset id map (and reverse token address, token id)
            if (operation == CMA_LEDGER_OP_CREATE || operation == CMA_LEDGER_OP_FIND_OR_CREATE) {
                if (next_asset_id >= max_assets) {
                    throw CmaException("Max assets reached", CMA_LEDGER_ERROR_MAX_ASSETS_REACHED);
                }
                std::pair<asset_to_lassid_t::iterator, bool> insertion_result_addr =
                    asset_to_lassid.insert({asset_key, next_asset_id});
                if (!insertion_result_addr.second) {
                    // Key already existed, value was not overwritten
                    throw CmaException("Asset Key already exists", CMA_LEDGER_ERROR_INSERTION_ERROR);
                }

                cma_ledger_asset_struct_t new_asset{};
                new_asset.type = asset_type;
                std::ignore = std::copy_n(std::begin(token_address->data), CMA_ABI_ADDRESS_LENGTH,
                    std::begin(new_asset.token_address.data));
                std::ignore =
                    std::copy_n(std::begin(token_id->data), CMA_ABI_ID_LENGTH, std::begin(new_asset.token_id.data));
                std::pair<lassid_to_asset_t::iterator, bool> insertion_result =
                    lassid_to_asset.insert({next_asset_id, new_asset});
                if (!insertion_result.second) {
                    // shouldn't be here
                    throw CmaException("Asset ID already exists", CMA_LEDGER_ERROR_INSERTION_ERROR);
                }

                if (asset_id != nullptr) {
                    *asset_id = next_asset_id;
                }
                next_asset_id++;
            }
            break;
        }
        default:
            throw CmaException("Invalid asset type", -EINVAL);
    }
    flush();
}

auto cma_ledger_memory::get_account_count() -> size_t {
    return laccid_to_account.size();
}

auto cma_ledger_memory::find_account(cma_ledger_account_id_t account_id, cma_ledger_account_t *account,
    size_t *n_balances) -> bool {
    auto find_result = laccid_to_account.find(account_id);
    if (find_result == laccid_to_account.end()) {
        return false;
    }

    // account found
    if (account != nullptr) {
        account->type = find_result->second.account.type;
        std::ignore = std::copy_n(std::begin(find_result->second.account.account_id.data), CMA_ABI_ID_LENGTH,
            std::begin(account->account_id.data));
    }
    if (n_balances != nullptr) {
        *n_balances = find_result->second.n_balances;
    }

    return true;
}

auto cma_ledger_memory::remove_account(cma_ledger_account_id_t account_id) -> void {
    auto find_result = laccid_to_account.find(account_id);
    if (find_result == laccid_to_account.end()) {
        throw CmaException("Account not found", CMA_LEDGER_ERROR_ACCOUNT_NOT_FOUND);
    }
    if (find_result->second.n_balances > 0) {
        throw CmaException("Account still have balances", CMA_LEDGER_ERROR_ACCOUNT_BALANCE);
    }

    switch (find_result->second.account.type) {
        case CMA_LEDGER_ACCOUNT_TYPE_ID: {
            break;
        }
        case CMA_LEDGER_ACCOUNT_TYPE_WALLET_ADDRESS:
        case CMA_LEDGER_ACCOUNT_TYPE_ACCOUNT_ID: {
            cma_ledger_account_key_bytes_t account_key;
            std::ignore = std::copy_n(std::begin(find_result->second.account.account_id.data), CMA_ABI_ID_LENGTH,
                account_key.begin());
            if (account_to_laccid.erase(account_key) == 0) {
                throw CmaException("Coundn't erase account key map", CMA_LEDGER_ERROR_REMOVE);
            }
            break;
        }
        default: {
            // shouldn't be here (wrongly added to map)
            throw CmaException("Invalid account type", -EINVAL);
        }
    }

    if (laccid_to_account.erase(account_id) == 0) {
        throw CmaException("Coundn't erase account id map", CMA_LEDGER_ERROR_REMOVE);
    }
}
void cma_ledger_memory::retrieve_account(cma_ledger_account_id_t *account_id, cma_ledger_account_t *account,
    const void *addr_accid, size_t *n_balances, cma_ledger_account_type_t &account_type,
    cma_ledger_retrieve_operation_t operation) {

    switch (account_type) {
        case CMA_LEDGER_ACCOUNT_TYPE_ID: {
            // find by id, create with no account (don't create account to laccid)
            // ignores type in account struct

            // 1: look for account_id
            if (account_id == nullptr) {
                throw CmaException("Invalid account id ptr", -EINVAL);
            }
            if (operation == CMA_LEDGER_OP_FIND || operation == CMA_LEDGER_OP_FIND_OR_CREATE ||
                operation == CMA_LEDGER_OP_FIND_AND_REMOVE) {
                if (cma_ledger_memory::find_account(*account_id, account, n_balances)) {
                    if (account != nullptr) {
                        account_type = account->type;
                    }
                    if (operation == CMA_LEDGER_OP_FIND_AND_REMOVE) {
                        remove_account(*account_id);
                    }
                    return;
                }
                if (operation == CMA_LEDGER_OP_FIND || operation == CMA_LEDGER_OP_FIND_AND_REMOVE) {
                    throw CmaException("Account not found", CMA_LEDGER_ERROR_ACCOUNT_NOT_FOUND);
                }
            }

            // 2: create account id map (but no reverse)
            if (operation == CMA_LEDGER_OP_CREATE || operation == CMA_LEDGER_OP_FIND_OR_CREATE) {
                if (next_account_id >= max_accounts) {
                    throw CmaException("Max accounts reached", CMA_LEDGER_ERROR_MAX_ACCOUNTS_REACHED);
                }
                cma_ledger_account_struct_t new_account{};
                new_account.account.type = account_type;
                std::pair<laccid_to_account_t::iterator, bool> insertion_result =
                    laccid_to_account.insert({next_account_id, new_account});
                if (!insertion_result.second) {
                    // shouldn't be here
                    throw CmaException("Account ID already exists", CMA_LEDGER_ERROR_INSERTION_ERROR);
                }

                *account_id = next_account_id;
                next_account_id++;
            }
            break;
        }
        case CMA_LEDGER_ACCOUNT_TYPE_WALLET_ADDRESS:
        case CMA_LEDGER_ACCOUNT_TYPE_ACCOUNT_ID: {
            // find by wallet address, create with address (create account to laccid)

            cma_ledger_account_type_t account_type_local = account_type;
            cma_ledger_account_struct_t account_local = {};
            if (addr_accid != nullptr) {
                const uint8_t *addr_accid_ptr = static_cast<const uint8_t *>(addr_accid);
                if (account_type_local == CMA_LEDGER_ACCOUNT_TYPE_ACCOUNT_ID &&
                    start_with_zeros(addr_accid_ptr, CMA_ABI_ID_LENGTH - CMA_ABI_ADDRESS_LENGTH)) {
                    account_type_local = CMA_LEDGER_ACCOUNT_TYPE_WALLET_ADDRESS;
                    addr_accid_ptr += CMA_ABI_ID_LENGTH - CMA_ABI_ADDRESS_LENGTH;
                }
                if (account_type_local == CMA_LEDGER_ACCOUNT_TYPE_WALLET_ADDRESS) {
                    std::ignore = std::copy_n(addr_accid_ptr, CMA_ABI_ADDRESS_LENGTH,
                        static_cast<uint8_t *>(account_local.account.address.data));
                } else if (account_type_local == CMA_LEDGER_ACCOUNT_TYPE_ACCOUNT_ID) {
                    std::ignore = std::copy_n(addr_accid_ptr, CMA_ABI_ID_LENGTH,
                        static_cast<uint8_t *>(account_local.account.account_id.data));
                }
            } else {
                if (account == nullptr) {
                    throw CmaException("Invalid account ptr", -EINVAL);
                }
                std::ignore = std::copy_n(std::begin(account->account_id.data), CMA_ABI_ID_LENGTH,
                    std::begin(account_local.account.account_id.data));
            }

            // 1: look for account
            // when using address ensure that fix bytes are zeroed
            if (account_type_local == CMA_LEDGER_ACCOUNT_TYPE_WALLET_ADDRESS) {
                memset(account_local.account.fix, 0, CMA_ABI_ID_LENGTH - CMA_ABI_ADDRESS_LENGTH);
            }
            cma_ledger_account_key_bytes_t account_key;
            std::ignore =
                std::copy_n(std::begin(account_local.account.account_id.data), CMA_ABI_ID_LENGTH, account_key.begin());

            if (operation == CMA_LEDGER_OP_FIND || operation == CMA_LEDGER_OP_FIND_OR_CREATE ||
                operation == CMA_LEDGER_OP_FIND_AND_REMOVE) {
                auto find_result_acc = account_to_laccid.find(account_key);
                if (find_result_acc != account_to_laccid.end()) {
                    if (!cma_ledger_memory::find_account(find_result_acc->second, &account_local.account, n_balances)) {
                        // shouldn't be here
                        throw CmaException("Account by id not found", CMA_LEDGER_ERROR_ACCOUNT_NOT_FOUND);
                    }
                    if (account_id != nullptr) {
                        *account_id = find_result_acc->second;
                    }
                    if (account != nullptr) {
                        account->type = account_local.account.type;
                        account_type = account_local.account.type;
                        std::ignore = std::copy_n(std::begin(account_local.account.account_id.data), CMA_ABI_ID_LENGTH,
                            std::begin(account->account_id.data));
                    }
                    if (operation == CMA_LEDGER_OP_FIND_AND_REMOVE) {
                        remove_account(find_result_acc->second);
                    }
                    return;
                }
                if (operation == CMA_LEDGER_OP_FIND || operation == CMA_LEDGER_OP_FIND_AND_REMOVE) {
                    throw CmaException("Account not found", CMA_LEDGER_ERROR_ACCOUNT_NOT_FOUND);
                }
            }

            // 2: create account id map (and reverse account)
            if (operation == CMA_LEDGER_OP_CREATE || operation == CMA_LEDGER_OP_FIND_OR_CREATE) {
                if (next_account_id >= max_accounts) {
                    throw CmaException("Max accounts reached", CMA_LEDGER_ERROR_MAX_ACCOUNTS_REACHED);
                }
                std::pair<account_to_laccid_t::iterator, bool> insertion_result_acc =
                    account_to_laccid.insert({account_key, next_account_id});
                if (!insertion_result_acc.second) {
                    // Key already existed, value was not overwritten
                    throw CmaException("Account Key already exists", CMA_LEDGER_ERROR_INSERTION_ERROR);
                }

                account_local.account.type = account_type_local; // set correct type
                std::pair<laccid_to_account_t::iterator, bool> insertion_result =
                    laccid_to_account.insert({next_account_id, account_local});
                if (!insertion_result.second) {
                    // shouldn't be here
                    throw CmaException("Account ID already exists", CMA_LEDGER_ERROR_INSERTION_ERROR);
                }

                if (account_id != nullptr) {
                    *account_id = next_account_id;
                }
                if (account != nullptr) {
                    account->type = account_local.account.type;
                    std::ignore = std::copy_n(std::begin(account_local.account.account_id.data), CMA_ABI_ID_LENGTH,
                        std::begin(account->account_id.data));
                }
                account_type = account_type_local;
                next_account_id++;
            }
            break;
        }
        default:
            throw CmaException("Invalid asset type", -EINVAL);
    }
    flush();
}

void cma_ledger_memory::get_account_asset_balance(cma_ledger_asset_id_t asset_id, cma_ledger_account_id_t account_id,
    cma_amount_t *balance, cma_ledger_account_balance_info_t *account_balance_info) {
    auto find_result = account_asset_balance.find({asset_id, account_id});

    if (balance != nullptr) {
        if (find_result == account_asset_balance.end()) {
            std::fill_n(std::begin(balance->data), CMA_ABI_U256_LENGTH, (uint8_t) 0);
        } else {
            switch (find_result->second.type) {
                case CMA_LEDGER_BALANCE_TYPE_VIRTUAL: {
                    std::ignore = std::copy_n(std::begin(find_result->second.virtual_balance->amount.data),
                        CMA_ABI_U256_LENGTH, std::begin(balance->data));
                    break;
                }
                case CMA_LEDGER_BALANCE_TYPE_WITHDRAWABLE: {
                    std::ignore = std::copy_n(std::begin(find_result->second.withdrawable_balance->amount.data),
                        CMA_ABI_U256_LENGTH, std::begin(balance->data));
                    break;
                }
                default:
                    throw CmaException("Invalid balance type", -EINVAL);
            }
        }
    }

    if (account_balance_info != nullptr) {
        if (find_result == account_asset_balance.end() ||
            find_result->second.type != CMA_LEDGER_BALANCE_TYPE_WITHDRAWABLE) {
            account_balance_info->balance = nullptr;
            return;
        }
        account_balance_info->balance = find_result->second.withdrawable_balance.get();
        account_balance_info->index = find_result->second.withdrawable_balance.get() - balances;
        account_balance_info->offset = account_balance_info->index * sizeof(cma_ledger_account_balance_t) + mem_offset;
    }
}

void cma_ledger_memory::set_account_asset_balance(cma_ledger_asset_id_t asset_id, cma_ledger_account_id_t account_id,
    const cma_amount_t &balance) {
    auto find_result = account_asset_balance.find({asset_id, account_id});
    if (find_result == account_asset_balance.end()) {
        // create new entry
        if (account_asset_balance.size() >= max_balances) {
            throw CmaException("Max balances reached", CMA_LEDGER_ERROR_MAX_BALANCES_REACHED);
        }
        // check if it is withdrawable (if not create virtual balance)
        cma_balance_type_t balance_type;
        auto asset_find_result = lassid_to_asset.find(asset_id);
        if (asset_find_result == lassid_to_asset.end()) {
            throw CmaException("Asset by id not found", CMA_LEDGER_ERROR_ASSET_NOT_FOUND);
        }
        auto account_find_result = laccid_to_account.find(account_id);
        if (account_find_result == laccid_to_account.end()) {
            throw CmaException("Account by id not found", CMA_LEDGER_ERROR_ACCOUNT_NOT_FOUND);
        }
        if (asset_find_result->second.type == CMA_LEDGER_ASSET_TYPE_ID) {
            balance_type = CMA_LEDGER_BALANCE_TYPE_VIRTUAL;
        } else {
            if (account_find_result->second.account.type != CMA_LEDGER_ACCOUNT_TYPE_WALLET_ADDRESS) {
                balance_type = CMA_LEDGER_BALANCE_TYPE_VIRTUAL;
            } else {
                balance_type = CMA_LEDGER_BALANCE_TYPE_WITHDRAWABLE;
            }
        }

        cma_balance_t new_balance = {.type = balance_type};
        switch (balance_type) {
            case CMA_LEDGER_BALANCE_TYPE_VIRTUAL: {
                cma_ledger_account_virtual_balance_t new_virtual_balance = {};
                std::ignore = std::copy_n(std::begin(balance.data), CMA_ABI_U256_LENGTH,
                    std::begin(new_virtual_balance.amount.data));

                virtual_balances.push_back(new_virtual_balance);
                new_balance.virtual_balance = &virtual_balances.back();
                last_virtual_balances.push_back({asset_id, account_id});
                break;
            }
            case CMA_LEDGER_BALANCE_TYPE_WITHDRAWABLE: {
                auto new_index = last_balances.size();
                cma_ledger_account_balance_t *new_withdrawable_balance = &balances[new_index];
                // Zero the whole record first so padding and unset token fields are deterministic
                // even over a non-zeroed caller buffer (cma_ledger_init_buffer); the single backend
                // does the same. Fields not set below (e.g. token_* for BASE) stay zero.
                *new_withdrawable_balance = cma_ledger_account_balance_t{};
                // uint32_t type;
                new_withdrawable_balance->type = static_cast<uint32_t>(asset_find_result->second.type);
                // cma_abi_address_t owner;
                std::ignore = std::copy_n(std::begin(account_find_result->second.account.address.data),
                    CMA_ABI_ADDRESS_LENGTH, std::begin(new_withdrawable_balance->owner.data));

                // cma_amount_t amount;
                std::ignore = std::copy_n(std::begin(balance.data), CMA_ABI_U256_LENGTH,
                    std::begin(new_withdrawable_balance->amount.data));

                switch (asset_find_result->second.type) {
                    case CMA_LEDGER_ASSET_TYPE_ID:
                    case CMA_LEDGER_ASSET_TYPE_BASE: {
                        break;
                    }
                    case CMA_LEDGER_ASSET_TYPE_TOKEN_ADDRESS: {
                        // cma_token_address_t token;
                        std::ignore = std::copy_n(std::begin(asset_find_result->second.token_address.data),
                            CMA_ABI_ADDRESS_LENGTH, std::begin(new_withdrawable_balance->token_address.data));
                        break;
                    }
                    case CMA_LEDGER_ASSET_TYPE_TOKEN_ADDRESS_ID:
                    case CMA_LEDGER_ASSET_TYPE_TOKEN_ADDRESS_ID_AMOUNT: {
                        // cma_token_address_t token;
                        std::ignore = std::copy_n(std::begin(asset_find_result->second.token_address.data),
                            CMA_ABI_ADDRESS_LENGTH, std::begin(new_withdrawable_balance->token_address.data));
                        // cma_token_id_t token_id;
                        std::ignore = std::copy_n(std::begin(asset_find_result->second.token_id.data),
                            CMA_ABI_ID_LENGTH, std::begin(new_withdrawable_balance->token_id.data));
                        break;
                    }
                    default: {
                        // shouldn't be here (wrongly added to map)
                        throw CmaException("Invalid asset type", -EINVAL);
                    }
                }

                new_balance.withdrawable_balance = new_withdrawable_balance;
                last_balances.push_back({asset_id, account_id});
                break;
            }
            default:
                throw CmaException("Invalid balance type", -EINVAL);
        }

        cma_map_key_t balance_key = {asset_id, account_id};
        auto insertion_result = account_asset_balance.emplace(balance_key, new_balance);
        if (!insertion_result.second) {
            // shouldn't be here
            throw CmaException("Balance already exists", CMA_LEDGER_ERROR_INSERTION_ERROR);
        }
        account_find_result->second.n_balances++;

        return;
    }

    auto no_balance = is_zero(balance);

    switch (find_result->second.type) {
        case CMA_LEDGER_BALANCE_TYPE_VIRTUAL: {
            std::ignore = std::copy_n(std::begin(balance.data), CMA_ABI_U256_LENGTH,
                std::begin(find_result->second.virtual_balance->amount.data));
            if (no_balance) {
                // find account
                auto account_find_result = laccid_to_account.find(account_id);
                if (account_find_result == laccid_to_account.end()) {
                    throw CmaException("Account by id not found", CMA_LEDGER_ERROR_ACCOUNT_NOT_FOUND);
                }

                // transfer last to current
                if (account_asset_balance.size() > 1) {
                    // copy last balance from list to current position
                    if (last_virtual_balances.empty()) {
                        // shouldn't be here
                        throw CmaException("Last virtual balance key not found", CMA_LEDGER_ERROR_BALANCE_NOT_FOUND);
                    }
                    auto last_virtual_balance = last_virtual_balances.back();
                    auto find_result_last = account_asset_balance.find(last_virtual_balance);
                    if (find_result_last == account_asset_balance.end()) {
                        // shouldn't be here
                        throw CmaException("Last virtual balance not found", CMA_LEDGER_ERROR_BALANCE_NOT_FOUND);
                    }
                    auto current_virtual_balance = interprocess::find(last_virtual_balances, find_result->first);
                    if (current_virtual_balance == last_virtual_balances.end()) {
                        throw CmaException("Coundn't find current virtual balance", CMA_LEDGER_ERROR_BALANCE_NOT_FOUND);
                    }

                    // copy the last balance to current position
                    std::ignore = std::copy_n(std::begin(find_result_last->second.virtual_balance->amount.data),
                        CMA_ABI_U256_LENGTH, std::begin(find_result->second.virtual_balance->amount.data));

                    // point last balance to current position
                    find_result_last->second.virtual_balance = find_result->second.virtual_balance;
                    current_virtual_balance->first = last_virtual_balance.first;
                    current_virtual_balance->second = last_virtual_balance.second;
                }
                // update number of balances
                account_find_result->second.n_balances--;

                // remove last balance from lists
                last_virtual_balances.pop_back();
                virtual_balances.pop_back();

                // remove last balance
                if (account_asset_balance.erase(find_result->first) == 0) {
                    throw CmaException("Coundn't erase virtual balance", CMA_LEDGER_ERROR_REMOVE);
                }
            }
            break;
        }
        case CMA_LEDGER_BALANCE_TYPE_WITHDRAWABLE: {
            std::ignore = std::copy_n(std::begin(balance.data), CMA_ABI_U256_LENGTH,
                std::begin(find_result->second.withdrawable_balance->amount.data));
            if (no_balance) {
                // find account
                auto account_find_result = laccid_to_account.find(account_id);
                if (account_find_result == laccid_to_account.end()) {
                    throw CmaException("Account by id not found", CMA_LEDGER_ERROR_ACCOUNT_NOT_FOUND);
                }

                // transfer last to current
                if (account_asset_balance.size() > 1) {
                    // copy last balance from list to current position
                    if (last_balances.empty()) {
                        // shouldn't be here
                        throw CmaException("Last balance key not found", CMA_LEDGER_ERROR_BALANCE_NOT_FOUND);
                    }
                    auto last_balance = last_balances.back();
                    auto find_result_last = account_asset_balance.find(last_balance);
                    if (find_result_last == account_asset_balance.end()) {
                        // shouldn't be here
                        throw CmaException("Last balance not found", CMA_LEDGER_ERROR_BALANCE_NOT_FOUND);
                    }

                    auto current_balance = interprocess::find(last_balances, find_result->first);
                    if (current_balance == last_balances.end()) {
                        throw CmaException("Coundn't find current balance", CMA_LEDGER_ERROR_BALANCE_NOT_FOUND);
                    }

                    // copy the last balance to current position
                    if (last_balance.first != find_result->first.first ||
                        last_balance.second != find_result->first.second) {
                        find_result->second.withdrawable_balance->type =
                            find_result_last->second.withdrawable_balance->type;
                        std::ignore = std::copy_n(std::begin(find_result_last->second.withdrawable_balance->owner.data),
                            CMA_ABI_ADDRESS_LENGTH, std::begin(find_result->second.withdrawable_balance->owner.data));
                        std::ignore =
                            std::copy_n(std::begin(find_result_last->second.withdrawable_balance->token_address.data),
                                CMA_ABI_ADDRESS_LENGTH,
                                std::begin(find_result->second.withdrawable_balance->token_address.data));
                        std::ignore =
                            std::copy_n(std::begin(find_result_last->second.withdrawable_balance->token_id.data),
                                CMA_ABI_ID_LENGTH, std::begin(find_result->second.withdrawable_balance->token_id.data));
                        std::ignore =
                            std::copy_n(std::begin(find_result_last->second.withdrawable_balance->amount.data),
                                CMA_ABI_U256_LENGTH, std::begin(find_result->second.withdrawable_balance->amount.data));
                    }

                    // nullify last position
                    std::ignore =
                        std::fill_n(reinterpret_cast<uint8_t *>(find_result_last->second.withdrawable_balance.get()),
                            sizeof(cma_ledger_account_balance_t), (uint8_t) 0);

                    // point last balance to current position
                    find_result_last->second.withdrawable_balance = find_result->second.withdrawable_balance;
                    current_balance->first = last_balance.first;
                    current_balance->second = last_balance.second;
                } else {
                    // nullify current position (is single in balance)
                    std::ignore =
                        std::fill_n(reinterpret_cast<uint8_t *>(find_result->second.withdrawable_balance.get()),
                            sizeof(cma_ledger_account_balance_t), (uint8_t) 0);
                }
                // update number of balances
                account_find_result->second.n_balances--;

                // remove last balance from lists
                last_balances.pop_back();

                // remove last balance
                if (account_asset_balance.erase(find_result->first) == 0) {
                    throw CmaException("Coundn't erase balance", CMA_LEDGER_ERROR_REMOVE);
                }
            }
            break;
        }
        default: {
            throw CmaException("Invalid balance type", -EINVAL);
        }
    }
}

// cma_ledger_memory uses the shared cma_ledger_base::deposit/withdraw/transfer; the overridden
// flush() persists the drive after each mutation.

auto cma_ledger_memory::get_balances() -> cma_ledger_account_balance_t * {
    return balances;
}

auto cma_ledger_memory::get_balances_size() -> size_t {
    return last_balances.size();
}

auto cma_ledger_memory::get_mem_offset() -> size_t {
    return mem_offset;
}

/*
 * Single-asset Ledger Impl
 */

size_t cma_ledger_single::estimate_required_size(size_t n_accounts) {
    // Per-account costs (static-prefix record + heap structures), accumulated with overflow-checked
    // size_t arithmetic. Same numeric result as before:
    //   (base + n_accounts*per_account) * 5 / 4 + MIN.
    constexpr size_t per_account = sizeof(cma_ledger_single_balance_t) + // withdrawable drive record (static prefix)
        (sizeof(cma_ledger_account_id_t) + sizeof(cma_single_account_t)) +              // id_to_account
        (sizeof(single_account_key_bytes_t) + sizeof(cma_ledger_account_id_t)) +        // account_to_id
        sizeof(cma_amount_t) +                                                          // virtual_balances
        2 * sizeof(cma_ledger_account_id_t);                                            // two id lists
    constexpr size_t base_bytes = sizeof(interprocess::void_allocator) + sizeof(id_to_account_t) +
        sizeof(account_to_id_t) + sizeof(virtual_balance_list_t) + 2 * sizeof(id_list_t) +
        sizeof(cma_ledger_account_id_t) + sizeof(cma_amount_t) + sizeof(cma_ledger_asset_type_t) +
        sizeof(cma_token_address_t) + sizeof(bool);

    size_t total = base_bytes;
    size_t term = 0;
    // The footer (MappedState::FOOTER_RESERVE) fits within the CMA_LEDGER_MIN_MEM_LENGTH slack added below.
    const bool ok = checked_mul(n_accounts, per_account, term) && checked_add(total, term, total) &&
        checked_mul(total, 5, total); // security factor (numerator; integer /4 applied below)
    if (!ok || !checked_add(total / 4, CMA_LEDGER_MIN_MEM_LENGTH, total)) {
        throw CmaException("estimate_required_size size overflow", -EOVERFLOW);
    }
    return total;
}

void cma_ledger_single::define_or_validate_asset(cma_ledger_asset_type_t asset_type,
    const cma_token_address_t *token_address) {
    if (asset_type != CMA_LEDGER_ASSET_TYPE_BASE && asset_type != CMA_LEDGER_ASSET_TYPE_TOKEN_ADDRESS) {
        throw CmaException("Single-asset ledger supports only ether (BASE) or one ERC20 (TOKEN_ADDRESS)", -EINVAL);
    }
    if (asset_type == CMA_LEDGER_ASSET_TYPE_TOKEN_ADDRESS && token_address == nullptr) {
        throw CmaException("Token address required for ERC20 single asset", -EINVAL);
    }
    if (!asset_defined) {
        // Fresh drive: persist the immutable asset descriptor.
        stored_asset_type = asset_type;
        if (token_address != nullptr) {
            std::ignore = std::copy_n(std::begin(token_address->data), CMA_ABI_ADDRESS_LENGTH,
                std::begin(stored_token_address.data));
        } else {
            std::fill_n(std::begin(stored_token_address.data), CMA_ABI_ADDRESS_LENGTH, (uint8_t) 0);
        }
        asset_defined = true;
        return;
    }
    // Reopen: the asset is immutable, the requested descriptor must match the stored one.
    if (stored_asset_type != asset_type) {
        throw CmaException("Asset type mismatch on reopen (single asset is immutable)", -EINVAL);
    }
    if (asset_type == CMA_LEDGER_ASSET_TYPE_TOKEN_ADDRESS &&
        std::memcmp(stored_token_address.data, token_address->data, CMA_ABI_ADDRESS_LENGTH) != 0) {
        throw CmaException("Token address mismatch on reopen (single asset is immutable)", -EINVAL);
    }
}

cma_ledger_single::cma_ledger_single(const char *memory_file_name, size_t offset, size_t mem_length, size_t n_accounts,
    cma_ledger_asset_type_t asset_type, const cma_token_address_t *token_address) :
    max_accounts(n_accounts),
    mem_offset(offset),
    m_state(memory_file_name, offset, mem_length,
        checked_prefix_bytes(n_accounts, sizeof(cma_ledger_single_balance_t))),
    records{reinterpret_cast<cma_ledger_single_balance_t *>(m_state.static_memory())},
    m_memory(m_state.managed()),
    m_allocator(*m_memory.find_or_construct<interprocess::void_allocator>(interprocess::unique_instance)(
        m_memory.get_segment_manager())),
    id_to_account{*m_memory.find_or_construct<id_to_account_t>(
        interprocess::unique_instance)(INIT_ACCOUNTS_CAPACITY, m_memory.get_segment_manager())},
    account_to_id{*m_memory.find_or_construct<account_to_id_t>(
        interprocess::unique_instance)(INIT_ACCOUNTS_CAPACITY, m_memory.get_segment_manager())},
    virtual_balances{*m_memory.find_or_construct<virtual_balance_list_t>(
        interprocess::unique_instance)(0, m_memory.get_segment_manager())},
    last_balances{*m_memory.find_or_construct<id_list_t>("last_balances")(0, m_memory.get_segment_manager())},
    last_virtual_balances{
        *m_memory.find_or_construct<id_list_t>("last_virtual_balances")(0, m_memory.get_segment_manager())},
    next_account_id{*m_memory.find_or_construct<cma_ledger_account_id_t>("next_account_id")(0)},
    total_supply{*m_memory.find_or_construct<cma_amount_t>("total_supply")()},
    stored_asset_type{*m_memory.find_or_construct<cma_ledger_asset_type_t>("asset_type")(CMA_LEDGER_ASSET_TYPE_BASE)},
    stored_token_address{*m_memory.find_or_construct<cma_token_address_t>("token_address")()},
    asset_defined{*m_memory.find_or_construct<bool>("asset_defined")(false)} {
    size_t required_size = cma_ledger_single::estimate_required_size(max_accounts);
    if (required_size > mem_length) {
        throw CmaException("Mem length too small", -ENOBUFS);
    }
    define_or_validate_asset(asset_type, token_address);
    virtual_balances.reserve(INIT_BALANCE);
    last_balances.reserve(INIT_BALANCE);
    last_virtual_balances.reserve(INIT_BALANCE);
}

cma_ledger_single::cma_ledger_single(void *mem_ptr, size_t mem_length, size_t n_accounts,
    cma_ledger_asset_type_t asset_type, const cma_token_address_t *token_address) :
    max_accounts(n_accounts),
    mem_offset(0),
    m_state(mem_ptr, mem_length, checked_prefix_bytes(n_accounts, sizeof(cma_ledger_single_balance_t))),
    records{reinterpret_cast<cma_ledger_single_balance_t *>(m_state.static_memory())},
    m_memory(m_state.managed()),
    m_allocator(*m_memory.find_or_construct<interprocess::void_allocator>(interprocess::unique_instance)(
        m_memory.get_segment_manager())),
    id_to_account{*m_memory.find_or_construct<id_to_account_t>(
        interprocess::unique_instance)(INIT_ACCOUNTS_CAPACITY, m_memory.get_segment_manager())},
    account_to_id{*m_memory.find_or_construct<account_to_id_t>(
        interprocess::unique_instance)(INIT_ACCOUNTS_CAPACITY, m_memory.get_segment_manager())},
    virtual_balances{*m_memory.find_or_construct<virtual_balance_list_t>(
        interprocess::unique_instance)(0, m_memory.get_segment_manager())},
    last_balances{*m_memory.find_or_construct<id_list_t>("last_balances")(0, m_memory.get_segment_manager())},
    last_virtual_balances{
        *m_memory.find_or_construct<id_list_t>("last_virtual_balances")(0, m_memory.get_segment_manager())},
    next_account_id{*m_memory.find_or_construct<cma_ledger_account_id_t>("next_account_id")(0)},
    total_supply{*m_memory.find_or_construct<cma_amount_t>("total_supply")()},
    stored_asset_type{*m_memory.find_or_construct<cma_ledger_asset_type_t>("asset_type")(CMA_LEDGER_ASSET_TYPE_BASE)},
    stored_token_address{*m_memory.find_or_construct<cma_token_address_t>("token_address")()},
    asset_defined{*m_memory.find_or_construct<bool>("asset_defined")(false)} {
    size_t required_size = cma_ledger_single::estimate_required_size(max_accounts);
    if (required_size > mem_length) {
        throw CmaException("Mem length too small", -ENOBUFS);
    }
    define_or_validate_asset(asset_type, token_address);
    virtual_balances.reserve(INIT_BALANCE);
    last_balances.reserve(INIT_BALANCE);
    last_virtual_balances.reserve(INIT_BALANCE);
}

void cma_ledger_single::flush() {
    m_state.sync();
}

void cma_ledger_single::clear() {
    for (size_t i = 0; i < last_balances.size(); ++i) {
        records[i] = cma_ledger_single_balance_t{};
    }
    virtual_balances.clear();
    last_balances.clear();
    last_virtual_balances.clear();
    account_to_id.clear();
    id_to_account.clear();
    next_account_id = 0;
    total_supply = cma_amount_t{};
    // The asset descriptor is immutable and intentionally preserved across clear().
    flush();
}

auto cma_ledger_single::get_asset_count() -> size_t {
    return asset_defined ? 1 : 0;
}

auto cma_ledger_single::find_asset(cma_ledger_asset_id_t asset_id, cma_ledger_asset_type_t *asset_type,
    cma_token_address_t *token_address, cma_token_id_t * /*token_id*/, cma_amount_t *supply) -> bool {
    if (asset_id != 0 || !asset_defined) {
        return false;
    }
    if (asset_type != nullptr) {
        *asset_type = stored_asset_type;
    }
    if (token_address != nullptr && stored_asset_type == CMA_LEDGER_ASSET_TYPE_TOKEN_ADDRESS) {
        std::ignore =
            std::copy_n(std::begin(stored_token_address.data), CMA_ABI_ADDRESS_LENGTH, std::begin(token_address->data));
    }
    if (supply != nullptr) {
        *supply = total_supply;
    }
    return true;
}

void cma_ledger_single::retrieve_asset(cma_ledger_asset_id_t *asset_id, cma_token_address_t *token_address,
    cma_token_id_t *token_id, cma_amount_t *out_total_supply, cma_ledger_asset_type_t &asset_type,
    cma_ledger_retrieve_operation_t operation) {
    // The single asset is fixed at init (id 0) and immutable.
    if (operation == CMA_LEDGER_OP_FIND_AND_REMOVE) {
        throw CmaException("Cannot remove the fixed single asset", -EINVAL);
    }
    if (operation == CMA_LEDGER_OP_CREATE) {
        throw CmaException("Single asset already exists", CMA_LEDGER_ERROR_INSERTION_ERROR);
    }
    // CMA_LEDGER_OP_FIND / CMA_LEDGER_OP_FIND_OR_CREATE: return the fixed asset.
    if (asset_id != nullptr) {
        *asset_id = 0;
    }
    if (!find_asset(0, &asset_type, token_address, token_id, out_total_supply)) {
        throw CmaException("Asset not found", CMA_LEDGER_ERROR_ASSET_NOT_FOUND);
    }
}

auto cma_ledger_single::get_account_count() -> size_t {
    return id_to_account.size();
}

auto cma_ledger_single::find_account(cma_ledger_account_id_t account_id, cma_ledger_account_t *account,
    size_t *n_balances) -> bool {
    auto find_result = id_to_account.find(account_id);
    if (find_result == id_to_account.end()) {
        return false;
    }
    if (account != nullptr) {
        account->type = find_result->second.account.type;
        std::ignore = std::copy_n(std::begin(find_result->second.account.account_id.data), CMA_ABI_ID_LENGTH,
            std::begin(account->account_id.data));
    }
    if (n_balances != nullptr) {
        *n_balances = (find_result->second.kind == balance_kind::NONE) ? 0 : 1;
    }
    return true;
}

auto cma_ledger_single::remove_account(cma_ledger_account_id_t account_id) -> void {
    auto find_result = id_to_account.find(account_id);
    if (find_result == id_to_account.end()) {
        throw CmaException("Account not found", CMA_LEDGER_ERROR_ACCOUNT_NOT_FOUND);
    }
    if (find_result->second.kind != balance_kind::NONE) {
        throw CmaException("Account still has a balance", CMA_LEDGER_ERROR_ACCOUNT_BALANCE);
    }
    // Remove the reverse identity mapping for keyed (non-anonymous) accounts.
    if (find_result->second.account.type != CMA_LEDGER_ACCOUNT_TYPE_ID) {
        single_account_key_bytes_t account_key{};
        std::ignore = std::copy_n(std::begin(find_result->second.account.account_id.data), CMA_ABI_ID_LENGTH,
            account_key.begin());
        if (account_to_id.erase(account_key) == 0) {
            throw CmaException("Couldn't erase account key map", CMA_LEDGER_ERROR_REMOVE);
        }
    }
    if (id_to_account.erase(account_id) == 0) {
        throw CmaException("Couldn't erase account id map", CMA_LEDGER_ERROR_REMOVE);
    }
}

void cma_ledger_single::retrieve_account(cma_ledger_account_id_t *account_id, cma_ledger_account_t *account,
    const void *addr_accid, size_t *n_balances, cma_ledger_account_type_t &account_type,
    cma_ledger_retrieve_operation_t operation) {
    switch (account_type) {
        case CMA_LEDGER_ACCOUNT_TYPE_ID: {
            // Anonymous account: keyed only by its sequential id (no reverse map).
            if (account_id == nullptr) {
                throw CmaException("Invalid account id ptr", -EINVAL);
            }
            if (operation == CMA_LEDGER_OP_FIND || operation == CMA_LEDGER_OP_FIND_OR_CREATE ||
                operation == CMA_LEDGER_OP_FIND_AND_REMOVE) {
                if (find_account(*account_id, account, n_balances)) {
                    if (account != nullptr) {
                        account_type = account->type;
                    }
                    if (operation == CMA_LEDGER_OP_FIND_AND_REMOVE) {
                        remove_account(*account_id);
                    }
                    return;
                }
                if (operation == CMA_LEDGER_OP_FIND || operation == CMA_LEDGER_OP_FIND_AND_REMOVE) {
                    throw CmaException("Account not found", CMA_LEDGER_ERROR_ACCOUNT_NOT_FOUND);
                }
            }
            if (operation == CMA_LEDGER_OP_CREATE || operation == CMA_LEDGER_OP_FIND_OR_CREATE) {
                if (next_account_id >= max_accounts) {
                    throw CmaException("Max accounts reached", CMA_LEDGER_ERROR_MAX_ACCOUNTS_REACHED);
                }
                cma_single_account_t new_account = {};
                new_account.account.type = CMA_LEDGER_ACCOUNT_TYPE_ID;
                new_account.kind = balance_kind::NONE;
                new_account.index = 0;
                if (!id_to_account.insert({next_account_id, new_account}).second) {
                    throw CmaException("Account ID already exists", CMA_LEDGER_ERROR_INSERTION_ERROR);
                }
                *account_id = next_account_id;
                next_account_id++;
            }
            break;
        }
        case CMA_LEDGER_ACCOUNT_TYPE_WALLET_ADDRESS:
        case CMA_LEDGER_ACCOUNT_TYPE_ACCOUNT_ID: {
            cma_ledger_account_type_t account_type_local = account_type;
            cma_single_account_t account_local = {};
            if (addr_accid != nullptr) {
                const uint8_t *addr_accid_ptr = static_cast<const uint8_t *>(addr_accid);
                if (account_type_local == CMA_LEDGER_ACCOUNT_TYPE_ACCOUNT_ID &&
                    start_with_zeros(addr_accid_ptr, CMA_ABI_ID_LENGTH - CMA_ABI_ADDRESS_LENGTH)) {
                    account_type_local = CMA_LEDGER_ACCOUNT_TYPE_WALLET_ADDRESS;
                    addr_accid_ptr += CMA_ABI_ID_LENGTH - CMA_ABI_ADDRESS_LENGTH;
                }
                if (account_type_local == CMA_LEDGER_ACCOUNT_TYPE_WALLET_ADDRESS) {
                    std::ignore = std::copy_n(addr_accid_ptr, CMA_ABI_ADDRESS_LENGTH,
                        static_cast<uint8_t *>(account_local.account.address.data));
                } else {
                    std::ignore = std::copy_n(addr_accid_ptr, CMA_ABI_ID_LENGTH,
                        static_cast<uint8_t *>(account_local.account.account_id.data));
                }
            } else {
                if (account == nullptr) {
                    throw CmaException("Invalid account ptr", -EINVAL);
                }
                std::ignore = std::copy_n(std::begin(account->account_id.data), CMA_ABI_ID_LENGTH,
                    std::begin(account_local.account.account_id.data));
            }
            // When keyed by address, the high (fix) bytes must be zero so the key is the padded address.
            if (account_type_local == CMA_LEDGER_ACCOUNT_TYPE_WALLET_ADDRESS) {
                std::memset(account_local.account.fix, 0, CMA_ABI_ID_LENGTH - CMA_ABI_ADDRESS_LENGTH);
            }
            single_account_key_bytes_t account_key{};
            std::ignore =
                std::copy_n(std::begin(account_local.account.account_id.data), CMA_ABI_ID_LENGTH, account_key.begin());

            if (operation == CMA_LEDGER_OP_FIND || operation == CMA_LEDGER_OP_FIND_OR_CREATE ||
                operation == CMA_LEDGER_OP_FIND_AND_REMOVE) {
                auto find_result = account_to_id.find(account_key);
                if (find_result != account_to_id.end()) {
                    if (!find_account(find_result->second, &account_local.account, n_balances)) {
                        throw CmaException("Account by id not found", CMA_LEDGER_ERROR_ACCOUNT_NOT_FOUND);
                    }
                    if (account_id != nullptr) {
                        *account_id = find_result->second;
                    }
                    if (account != nullptr) {
                        account->type = account_local.account.type;
                        account_type = account_local.account.type;
                        std::ignore = std::copy_n(std::begin(account_local.account.account_id.data), CMA_ABI_ID_LENGTH,
                            std::begin(account->account_id.data));
                    }
                    if (operation == CMA_LEDGER_OP_FIND_AND_REMOVE) {
                        remove_account(find_result->second);
                    }
                    return;
                }
                if (operation == CMA_LEDGER_OP_FIND || operation == CMA_LEDGER_OP_FIND_AND_REMOVE) {
                    throw CmaException("Account not found", CMA_LEDGER_ERROR_ACCOUNT_NOT_FOUND);
                }
            }
            if (operation == CMA_LEDGER_OP_CREATE || operation == CMA_LEDGER_OP_FIND_OR_CREATE) {
                if (next_account_id >= max_accounts) {
                    throw CmaException("Max accounts reached", CMA_LEDGER_ERROR_MAX_ACCOUNTS_REACHED);
                }
                if (!account_to_id.insert({account_key, next_account_id}).second) {
                    throw CmaException("Account Key already exists", CMA_LEDGER_ERROR_INSERTION_ERROR);
                }
                account_local.account.type = account_type_local;
                account_local.kind = balance_kind::NONE;
                account_local.index = 0;
                if (!id_to_account.insert({next_account_id, account_local}).second) {
                    throw CmaException("Account ID already exists", CMA_LEDGER_ERROR_INSERTION_ERROR);
                }
                if (account_id != nullptr) {
                    *account_id = next_account_id;
                }
                if (account != nullptr) {
                    account->type = account_local.account.type;
                    std::ignore = std::copy_n(std::begin(account_local.account.account_id.data), CMA_ABI_ID_LENGTH,
                        std::begin(account->account_id.data));
                }
                account_type = account_type_local;
                next_account_id++;
            }
            break;
        }
        default:
            throw CmaException("Invalid account type", -EINVAL);
    }
    flush();
}

void cma_ledger_single::set_asset_supply(cma_ledger_asset_id_t asset_id, cma_amount_t &supply) {
    if (asset_id != 0 || !asset_defined) {
        throw CmaException("Asset by id not found", CMA_LEDGER_ERROR_ASSET_NOT_FOUND);
    }
    total_supply = supply;
}

void cma_ledger_single::get_account_asset_balance(cma_ledger_asset_id_t /*asset_id*/,
    cma_ledger_account_id_t account_id, cma_amount_t *balance,
    cma_ledger_account_balance_info_t *account_balance_info) {
    auto find_result = id_to_account.find(account_id);

    if (balance != nullptr) {
        u96_to_amount(0, 0, *balance);
        if (find_result != id_to_account.end()) {
            switch (find_result->second.kind) {
                case balance_kind::WITHDRAWABLE:
                    u96_to_amount(records[find_result->second.index].balance_lo,
                        records[find_result->second.index].balance_hi, *balance);
                    break;
                case balance_kind::VIRTUAL:
                    *balance = virtual_balances[find_result->second.index];
                    break;
                case balance_kind::NONE:
                    break;
            }
        }
    }

    if (account_balance_info != nullptr) {
        if (find_result == id_to_account.end() || find_result->second.kind != balance_kind::WITHDRAWABLE) {
            account_balance_info->balance = nullptr;
            return;
        }
        const size_t index = find_result->second.index;
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
        account_balance_info->balance = reinterpret_cast<cma_ledger_account_balance_t *>(&records[index]);
        account_balance_info->index = index;
        account_balance_info->offset = index * sizeof(cma_ledger_single_balance_t) + mem_offset;
    }
}

void cma_ledger_single::set_account_asset_balance(cma_ledger_asset_id_t /*asset_id*/,
    cma_ledger_account_id_t account_id, const cma_amount_t &balance) {
    auto find_result = id_to_account.find(account_id);
    if (find_result == id_to_account.end()) {
        throw CmaException("Account by id not found", CMA_LEDGER_ERROR_ACCOUNT_NOT_FOUND);
    }
    auto &acc = find_result->second;
    // Only withdrawable (wallet-address) balances live in the 96-bit drive records; virtual
    // balances hold the full 256-bit amount.
    const bool withdrawable = (acc.account.type == CMA_LEDGER_ACCOUNT_TYPE_WALLET_ADDRESS);
    uint64_t new_lo = 0;
    uint32_t new_hi = 0;
    if (withdrawable && !amount_to_u96(balance, new_lo, new_hi)) {
        throw CmaException("Asset balance overflow (exceeds 96 bits)", CMA_LEDGER_ERROR_BALANCE_OVERFLOW);
    }
    const bool zero = is_zero(balance);

    if (acc.kind == balance_kind::NONE) {
        if (zero) {
            return; // no slot needed for a zero balance
        }
        // Allocate a slot: withdrawable accounts go to the drive, others to the heap virtual list.
        if (withdrawable) {
            if (last_balances.size() >= max_accounts) {
                throw CmaException("Max balances reached", CMA_LEDGER_ERROR_MAX_BALANCES_REACHED);
            }
            const size_t index = last_balances.size();
            records[index] = cma_ledger_single_balance_t{};
            records[index].balance_lo = new_lo;
            records[index].balance_hi = new_hi;
            std::ignore = std::copy_n(std::begin(acc.account.address.data), CMA_ABI_ADDRESS_LENGTH,
                std::begin(records[index].address.data));
            last_balances.push_back(account_id);
            acc.kind = balance_kind::WITHDRAWABLE;
            acc.index = index;
        } else {
            virtual_balances.push_back(balance);
            last_virtual_balances.push_back(account_id);
            acc.kind = balance_kind::VIRTUAL;
            acc.index = virtual_balances.size() - 1;
        }
        return;
    }

    if (!zero) {
        // Update an existing slot in place.
        if (acc.kind == balance_kind::WITHDRAWABLE) {
            records[acc.index].balance_lo = new_lo;
            records[acc.index].balance_hi = new_hi;
        } else {
            virtual_balances[acc.index] = balance;
        }
        return;
    }

    // Balance reached zero: free the slot, keeping the list dense via swap-with-last.
    if (acc.kind == balance_kind::WITHDRAWABLE) {
        const size_t last_index = last_balances.size() - 1;
        if (acc.index != last_index) {
            const cma_ledger_account_id_t moved_id = last_balances[last_index];
            records[acc.index] = records[last_index];
            last_balances[acc.index] = moved_id;
            auto moved = id_to_account.find(moved_id);
            if (moved != id_to_account.end()) {
                moved->second.index = acc.index;
            }
        }
        records[last_index] = cma_ledger_single_balance_t{};
        last_balances.pop_back();
    } else {
        const size_t last_index = last_virtual_balances.size() - 1;
        if (acc.index != last_index) {
            const cma_ledger_account_id_t moved_id = last_virtual_balances[last_index];
            virtual_balances[acc.index] = virtual_balances[last_index];
            last_virtual_balances[acc.index] = moved_id;
            auto moved = id_to_account.find(moved_id);
            if (moved != id_to_account.end()) {
                moved->second.index = acc.index;
            }
        }
        virtual_balances.pop_back();
        last_virtual_balances.pop_back();
    }
    acc.kind = balance_kind::NONE;
    acc.index = 0;
}

void cma_ledger_single::deposit(cma_ledger_asset_id_t asset_id, cma_ledger_account_id_t to_account_id,
    const cma_amount_t &deposit) {
    if (asset_id != 0) {
        throw CmaException("Asset by id not found", CMA_LEDGER_ERROR_ASSET_NOT_FOUND);
    }
    if (is_zero(deposit)) {
        throw CmaException("Can't deposit zero", CMA_LEDGER_ERROR_BALANCE_OVERFLOW);
    }
    cma_amount_t curr_supply = {};
    if (!find_asset(0, nullptr, nullptr, nullptr, &curr_supply)) {
        throw CmaException("Asset by id not found", CMA_LEDGER_ERROR_ASSET_NOT_FOUND);
    }
    cma_amount_t new_supply = {};
    if (!amount_checked_add(new_supply, curr_supply, deposit)) {
        throw CmaException("Asset supply overflow", CMA_LEDGER_ERROR_SUPPLY_OVERFLOW);
    }
    if (!find_account(to_account_id, nullptr, nullptr)) {
        throw CmaException("Account by id not found", CMA_LEDGER_ERROR_ACCOUNT_NOT_FOUND);
    }
    cma_amount_t curr_balance = {};
    get_account_asset_balance(0, to_account_id, &curr_balance, nullptr);
    cma_amount_t new_balance = {};
    if (!amount_checked_add(new_balance, curr_balance, deposit)) {
        throw CmaException("Asset balance overflow", CMA_LEDGER_ERROR_BALANCE_OVERFLOW);
    }
    // Atomic update: set_account_asset_balance width-checks a withdrawable (96-bit drive record)
    // balance before mutating anything, and the supply set afterwards cannot fail.
    set_account_asset_balance(0, to_account_id, new_balance);
    set_asset_supply(0, new_supply);
    flush();
}

void cma_ledger_single::withdraw(cma_ledger_asset_id_t asset_id, cma_ledger_account_id_t from_account_id,
    const cma_amount_t &withdrawal) {
    if (asset_id != 0) {
        throw CmaException("Asset by id not found", CMA_LEDGER_ERROR_ASSET_NOT_FOUND);
    }
    cma_amount_t curr_supply = {};
    if (!find_asset(0, nullptr, nullptr, nullptr, &curr_supply)) {
        throw CmaException("Asset by id not found", CMA_LEDGER_ERROR_ASSET_NOT_FOUND);
    }
    cma_amount_t new_supply = {};
    if (!amount_checked_sub(new_supply, curr_supply, withdrawal)) {
        throw CmaException("Asset supply underflow", CMA_LEDGER_ERROR_SUPPLY_OVERFLOW);
    }
    if (!find_account(from_account_id, nullptr, nullptr)) {
        throw CmaException("Account by id not found", CMA_LEDGER_ERROR_ACCOUNT_NOT_FOUND);
    }
    cma_amount_t curr_balance = {};
    get_account_asset_balance(0, from_account_id, &curr_balance, nullptr);
    cma_amount_t new_balance = {};
    if (!amount_checked_sub(new_balance, curr_balance, withdrawal)) {
        throw CmaException("Insufficient funds", CMA_LEDGER_ERROR_INSUFFICIENT_FUNDS);
    }
    set_account_asset_balance(0, from_account_id, new_balance);
    set_asset_supply(0, new_supply);
    flush();
}

void cma_ledger_single::transfer(cma_ledger_asset_id_t asset_id, cma_ledger_account_id_t from_account_id,
    cma_ledger_account_id_t to_account_id, const cma_amount_t &amount) {
    if (asset_id != 0) {
        throw CmaException("Asset by id not found", CMA_LEDGER_ERROR_ASSET_NOT_FOUND);
    }
    cma_amount_t curr_supply = {};
    if (!find_asset(0, nullptr, nullptr, nullptr, &curr_supply)) {
        throw CmaException("Asset by id not found", CMA_LEDGER_ERROR_ASSET_NOT_FOUND);
    }
    if (from_account_id == to_account_id) {
        throw CmaException("Account from equal to account to", -EINVAL);
    }
    if (!find_account(from_account_id, nullptr, nullptr)) {
        throw CmaException("Account from not found", CMA_LEDGER_ERROR_ACCOUNT_NOT_FOUND);
    }
    cma_amount_t curr_balance_from = {};
    get_account_asset_balance(0, from_account_id, &curr_balance_from, nullptr);
    cma_amount_t new_balance_from = {};
    if (!amount_checked_sub(new_balance_from, curr_balance_from, amount)) {
        throw CmaException("Insufficient funds", CMA_LEDGER_ERROR_INSUFFICIENT_FUNDS);
    }
    cma_ledger_account_t to_account = {};
    if (!find_account(to_account_id, &to_account, nullptr)) {
        throw CmaException("Account to not found", CMA_LEDGER_ERROR_ACCOUNT_NOT_FOUND);
    }
    cma_amount_t curr_balance_to = {};
    get_account_asset_balance(0, to_account_id, &curr_balance_to, nullptr);
    cma_amount_t new_balance_to = {};
    if (!amount_checked_add(new_balance_to, curr_balance_to, amount)) {
        throw CmaException("Balance overflow", CMA_LEDGER_ERROR_BALANCE_OVERFLOW);
    }
    // Atomic update: the from-balance is mutated first, so a withdrawable (96-bit drive record)
    // to-balance must be width-checked before touching any state. The from-balance only shrinks
    // and always fits its slot.
    uint64_t to_lo = 0;
    uint32_t to_hi = 0;
    if (to_account.type == CMA_LEDGER_ACCOUNT_TYPE_WALLET_ADDRESS && !amount_to_u96(new_balance_to, to_lo, to_hi)) {
        throw CmaException("Asset balance overflow (exceeds 96 bits)", CMA_LEDGER_ERROR_BALANCE_OVERFLOW);
    }
    set_account_asset_balance(0, from_account_id, new_balance_from);
    set_account_asset_balance(0, to_account_id, new_balance_to);
    flush();
}

auto cma_ledger_single::get_balances() -> cma_ledger_single_balance_t * {
    return records;
}

auto cma_ledger_single::get_balances_size() -> size_t {
    return last_balances.size();
}

auto cma_ledger_single::get_mem_offset() -> size_t {
    return mem_offset;
}
