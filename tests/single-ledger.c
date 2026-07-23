#include <assert.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "libcma/ledger.h"

#define N_ACCOUNTS 64UL
#define MEM_LENGTH (1UL * 1024 * 1024) //< State length
#define FILE_SIZE MEM_LENGTH           //< State file size
#define TMPFILE_PATH_SIZE 15

static int create_temp_file(char *filepath_template, size_t size) {
    int fd = mkstemp(filepath_template);
    if (fd == -1) {
        return -EBADF;
    }
    if (ftruncate(fd, size) == -1) {
        close(fd);
        unlink(filepath_template);
        return -EBADFD;
    }
    close(fd);
    return 0;
}

// Build a 256-bit big-endian amount from a 64-bit value.
static void make_amount(uint64_t value, cma_amount_t *out) {
    memset(out->data, 0, sizeof(out->data));
    for (int i = 0; i < 8; ++i) {
        out->data[sizeof(out->data) - 1 - i] = (uint8_t) (value & 0xFFU);
        value >>= 8;
    }
}

// Build a 256-bit big-endian amount from two 64-bit halves (value = hi64 * 2^64 + lo64).
static void make_amount_hi(uint64_t hi64, uint64_t lo64, cma_amount_t *out) {
    memset(out->data, 0, sizeof(out->data));
    for (int i = 0; i < 8; ++i) {
        out->data[sizeof(out->data) - 1 - i] = (uint8_t) (lo64 & 0xFFU);
        lo64 >>= 8;
        out->data[sizeof(out->data) - 9 - i] = (uint8_t) (hi64 & 0xFFU);
        hi64 >>= 8;
    }
}

// Read the low 64 bits of a 256-bit big-endian amount.
static uint64_t amount_low64(const cma_amount_t *amount) {
    uint64_t value = 0;
    for (size_t i = sizeof(amount->data) - 8; i < sizeof(amount->data); ++i) {
        value = (value << 8) | amount->data[i];
    }
    return value;
}

static cma_ledger_account_id_t make_wallet_account(cma_ledger_t *ledger, uint8_t last_byte) {
    cma_ledger_account_t account = {.address = {.data = {0}}};
    account.address.data[CMA_ABI_ADDRESS_LENGTH - 1] = last_byte;
    cma_ledger_account_id_t account_id = 0;
    cma_ledger_account_type_t account_type = CMA_LEDGER_ACCOUNT_TYPE_WALLET_ADDRESS;
    assert(cma_ledger_retrieve_account(ledger, &account_id, &account, NULL, NULL, &account_type,
               CMA_LEDGER_OP_FIND_OR_CREATE) == CMA_LEDGER_SUCCESS);
    return account_id;
}

void test_single_file_basic_and_reopen(void) {
    char path[TMPFILE_PATH_SIZE] = "/tmp/tmpXXXXXX";
    assert(create_temp_file(path, FILE_SIZE) == 0);

    cma_ledger_t ledger;
    assert(cma_ledger_init_single_file(&ledger, path, 0, MEM_LENGTH, N_ACCOUNTS, CMA_LEDGER_ASSET_TYPE_BASE, NULL) ==
        CMA_LEDGER_SUCCESS);

    // Fixed asset is id 0; FIND_OR_CREATE returns it, CREATE of another asset is rejected.
    cma_ledger_asset_id_t asset_id = 99;
    cma_ledger_asset_type_t asset_type = CMA_LEDGER_ASSET_TYPE_BASE;
    assert(cma_ledger_retrieve_asset(&ledger, &asset_id, NULL, NULL, NULL, &asset_type, CMA_LEDGER_OP_FIND_OR_CREATE) ==
        CMA_LEDGER_SUCCESS);
    assert(asset_id == 0);
    assert(cma_ledger_retrieve_asset(&ledger, &asset_id, NULL, NULL, NULL, &asset_type, CMA_LEDGER_OP_CREATE) ==
        CMA_LEDGER_ERROR_INSERTION_ERROR);

    cma_ledger_account_id_t account_id = make_wallet_account(&ledger, 0x11);

    cma_amount_t amount;
    make_amount(1000, &amount);
    assert(cma_ledger_deposit(&ledger, 0, account_id, &amount) == CMA_LEDGER_SUCCESS);

    cma_amount_t balance;
    cma_ledger_account_balance_info_t info = {0};
    assert(cma_ledger_get_balance(&ledger, 0, account_id, &balance, &info) == CMA_LEDGER_SUCCESS);
    assert(amount_low64(&balance) == 1000);
    // Wallet-address balance is withdrawable: it lives in the drive (non-null record, in-drive offset).
    assert(info.balance != NULL);
    assert(info.offset == (ptrdiff_t) (info.index * 32));

    cma_amount_t supply;
    assert(cma_ledger_retrieve_asset(&ledger, &asset_id, NULL, NULL, &supply, &asset_type, CMA_LEDGER_OP_FIND) ==
        CMA_LEDGER_SUCCESS);
    assert(amount_low64(&supply) == 1000);

    assert(cma_ledger_fini(&ledger) == CMA_LEDGER_SUCCESS);

    // Reopen the same drive: state persists.
    cma_ledger_t reopened;
    assert(cma_ledger_init_single_file(&reopened, path, 0, MEM_LENGTH, N_ACCOUNTS, CMA_LEDGER_ASSET_TYPE_BASE, NULL) ==
        CMA_LEDGER_SUCCESS);
    cma_ledger_account_id_t reopened_id = make_wallet_account(&reopened, 0x11);
    cma_amount_t reopened_balance;
    assert(cma_ledger_get_balance(&reopened, 0, reopened_id, &reopened_balance, NULL) == CMA_LEDGER_SUCCESS);
    assert(amount_low64(&reopened_balance) == 1000);
    assert(cma_ledger_fini(&reopened) == CMA_LEDGER_SUCCESS);

    // Reopen with a different asset descriptor: the single asset is immutable -> error.
    cma_token_address_t token = {.data = {0xaa}};
    cma_ledger_t mismatched;
    assert(cma_ledger_init_single_file(&mismatched, path, 0, MEM_LENGTH, N_ACCOUNTS,
               CMA_LEDGER_ASSET_TYPE_TOKEN_ADDRESS, &token) != CMA_LEDGER_SUCCESS);

    assert(unlink(path) == 0);
    printf("%s passed\n", __FUNCTION__);
}

void test_single_buffer_withdrawable_and_virtual(void) {
    uint8_t *buffer = malloc(MEM_LENGTH);
    assert(buffer != NULL);
    memset(buffer, 0, MEM_LENGTH);

    cma_ledger_t ledger;
    assert(cma_ledger_init_single_buffer(&ledger, buffer, MEM_LENGTH, N_ACCOUNTS, CMA_LEDGER_ASSET_TYPE_BASE, NULL) ==
        CMA_LEDGER_SUCCESS);

    // Wallet-address account -> withdrawable (in drive).
    cma_ledger_account_id_t wallet_id = make_wallet_account(&ledger, 0x22);
    cma_amount_t amount;
    make_amount(700, &amount);
    assert(cma_ledger_deposit(&ledger, 0, wallet_id, &amount) == CMA_LEDGER_SUCCESS);
    cma_ledger_account_balance_info_t wallet_info = {0};
    cma_amount_t wallet_balance;
    assert(cma_ledger_get_balance(&ledger, 0, wallet_id, &wallet_balance, &wallet_info) == CMA_LEDGER_SUCCESS);
    assert(amount_low64(&wallet_balance) == 700);
    assert(wallet_info.balance != NULL);

    // Internal (anonymous) account -> virtual (NOT in the drive).
    cma_ledger_account_id_t virtual_id = 0;
    cma_ledger_account_type_t virtual_type = CMA_LEDGER_ACCOUNT_TYPE_ID;
    assert(cma_ledger_retrieve_account(&ledger, &virtual_id, NULL, NULL, NULL, &virtual_type, CMA_LEDGER_OP_CREATE) ==
        CMA_LEDGER_SUCCESS);
    make_amount(500, &amount);
    assert(cma_ledger_deposit(&ledger, 0, virtual_id, &amount) == CMA_LEDGER_SUCCESS);
    cma_ledger_account_balance_info_t virtual_info = {0};
    cma_amount_t virtual_balance;
    assert(cma_ledger_get_balance(&ledger, 0, virtual_id, &virtual_balance, &virtual_info) == CMA_LEDGER_SUCCESS);
    assert(amount_low64(&virtual_balance) == 500);
    assert(virtual_info.balance == NULL); // virtual balances are not withdrawable

    assert(cma_ledger_fini(&ledger) == CMA_LEDGER_SUCCESS);
    free(buffer);
    printf("%s passed\n", __FUNCTION__);
}

void test_single_transfer_withdraw_overflow(void) {
    uint8_t *buffer = malloc(MEM_LENGTH);
    assert(buffer != NULL);
    memset(buffer, 0, MEM_LENGTH);

    cma_ledger_t ledger;
    assert(cma_ledger_init_single_buffer(&ledger, buffer, MEM_LENGTH, N_ACCOUNTS, CMA_LEDGER_ASSET_TYPE_BASE, NULL) ==
        CMA_LEDGER_SUCCESS);

    cma_ledger_account_id_t a = make_wallet_account(&ledger, 0x01);
    cma_ledger_account_id_t b = make_wallet_account(&ledger, 0x02);

    cma_amount_t amount;
    make_amount(1000, &amount);
    assert(cma_ledger_deposit(&ledger, 0, a, &amount) == CMA_LEDGER_SUCCESS);
    make_amount(500, &amount);
    assert(cma_ledger_deposit(&ledger, 0, b, &amount) == CMA_LEDGER_SUCCESS);

    // transfer 300 from a to b -> a=700, b=800
    make_amount(300, &amount);
    assert(cma_ledger_transfer(&ledger, 0, a, b, &amount) == CMA_LEDGER_SUCCESS);
    cma_amount_t balance;
    assert(cma_ledger_get_balance(&ledger, 0, a, &balance, NULL) == CMA_LEDGER_SUCCESS);
    assert(amount_low64(&balance) == 700);
    assert(cma_ledger_get_balance(&ledger, 0, b, &balance, NULL) == CMA_LEDGER_SUCCESS);
    assert(amount_low64(&balance) == 800);

    // withdraw more than the account balance (supply still covers it) -> insufficient funds
    make_amount(900, &amount);
    assert(cma_ledger_withdraw(&ledger, 0, a, &amount) == CMA_LEDGER_ERROR_INSUFFICIENT_FUNDS);

    // deposit pushing a wallet balance past 96 bits -> overflow error (not silent truncation)
    cma_amount_t huge;
    memset(huge.data, 0, sizeof(huge.data));
    huge.data[0] = 1; // 2^248
    assert(cma_ledger_deposit(&ledger, 0, a, &huge) == CMA_LEDGER_ERROR_BALANCE_OVERFLOW);
    // state unchanged after the rejected deposit
    assert(cma_ledger_get_balance(&ledger, 0, a, &balance, NULL) == CMA_LEDGER_SUCCESS);
    assert(amount_low64(&balance) == 700);

    assert(cma_ledger_fini(&ledger) == CMA_LEDGER_SUCCESS);
    free(buffer);
    printf("%s passed\n", __FUNCTION__);
}

void test_single_removal_and_compaction(void) {
    uint8_t *buffer = malloc(MEM_LENGTH);
    assert(buffer != NULL);
    memset(buffer, 0, MEM_LENGTH);

    cma_ledger_t ledger;
    assert(cma_ledger_init_single_buffer(&ledger, buffer, MEM_LENGTH, N_ACCOUNTS, CMA_LEDGER_ASSET_TYPE_BASE, NULL) ==
        CMA_LEDGER_SUCCESS);

    cma_ledger_account_id_t a = make_wallet_account(&ledger, 0x0a);
    cma_ledger_account_id_t b = make_wallet_account(&ledger, 0x0b);

    cma_amount_t amount;
    make_amount(100, &amount);
    assert(cma_ledger_deposit(&ledger, 0, a, &amount) == CMA_LEDGER_SUCCESS);
    make_amount(200, &amount);
    assert(cma_ledger_deposit(&ledger, 0, b, &amount) == CMA_LEDGER_SUCCESS);

    // Drain account a to zero: its drive slot is freed and b is compacted into place.
    make_amount(100, &amount);
    assert(cma_ledger_withdraw(&ledger, 0, a, &amount) == CMA_LEDGER_SUCCESS);

    cma_amount_t balance;
    cma_ledger_account_balance_info_t info = {0};
    assert(cma_ledger_get_balance(&ledger, 0, a, &balance, &info) == CMA_LEDGER_SUCCESS);
    assert(amount_low64(&balance) == 0);
    assert(info.balance == NULL); // slot released

    // b is still intact and addressable after compaction.
    info.balance = NULL;
    assert(cma_ledger_get_balance(&ledger, 0, b, &balance, &info) == CMA_LEDGER_SUCCESS);
    assert(amount_low64(&balance) == 200);
    assert(info.balance != NULL);

    // a can be removed now that it holds no balance.
    cma_ledger_account_t account = {.address = {.data = {0}}};
    account.address.data[CMA_ABI_ADDRESS_LENGTH - 1] = 0x0a;
    cma_ledger_account_id_t removed_id = 0;
    cma_ledger_account_type_t account_type = CMA_LEDGER_ACCOUNT_TYPE_WALLET_ADDRESS;
    assert(cma_ledger_retrieve_account(&ledger, &removed_id, &account, NULL, NULL, &account_type,
               CMA_LEDGER_OP_FIND_AND_REMOVE) == CMA_LEDGER_SUCCESS);

    assert(cma_ledger_fini(&ledger) == CMA_LEDGER_SUCCESS);
    free(buffer);
    printf("%s passed\n", __FUNCTION__);
}

void test_single_reset(void) {
    uint8_t *buffer = malloc(MEM_LENGTH);
    assert(buffer != NULL);
    memset(buffer, 0, MEM_LENGTH);

    cma_ledger_t ledger;
    assert(cma_ledger_init_single_buffer(&ledger, buffer, MEM_LENGTH, N_ACCOUNTS, CMA_LEDGER_ASSET_TYPE_BASE, NULL) ==
        CMA_LEDGER_SUCCESS);

    cma_ledger_account_id_t a = make_wallet_account(&ledger, 0x33);
    cma_amount_t amount;
    make_amount(1234, &amount);
    assert(cma_ledger_deposit(&ledger, 0, a, &amount) == CMA_LEDGER_SUCCESS);

    assert(cma_ledger_reset(&ledger) == CMA_LEDGER_SUCCESS);

    // Accounts are gone after reset, but the (immutable) asset is still defined.
    cma_ledger_account_t account = {.address = {.data = {0}}};
    account.address.data[CMA_ABI_ADDRESS_LENGTH - 1] = 0x33;
    cma_ledger_account_id_t found = 0;
    cma_ledger_account_type_t account_type = CMA_LEDGER_ACCOUNT_TYPE_WALLET_ADDRESS;
    assert(cma_ledger_retrieve_account(&ledger, &found, &account, NULL, NULL, &account_type, CMA_LEDGER_OP_FIND) ==
        CMA_LEDGER_ERROR_ACCOUNT_NOT_FOUND);

    cma_ledger_asset_id_t asset_id = 99;
    cma_ledger_asset_type_t asset_type = CMA_LEDGER_ASSET_TYPE_BASE;
    cma_amount_t supply;
    assert(cma_ledger_retrieve_asset(&ledger, &asset_id, NULL, NULL, &supply, &asset_type, CMA_LEDGER_OP_FIND) ==
        CMA_LEDGER_SUCCESS);
    assert(asset_id == 0);
    assert(amount_low64(&supply) == 0);

    assert(cma_ledger_fini(&ledger) == CMA_LEDGER_SUCCESS);
    free(buffer);
    printf("%s passed\n", __FUNCTION__);
}

void test_single_corrupted_footer(void) {
    char path[TMPFILE_PATH_SIZE] = "/tmp/tmpXXXXXX";
    assert(create_temp_file(path, FILE_SIZE) == 0);

    cma_ledger_t ledger;
    assert(cma_ledger_init_single_file(&ledger, path, 0, MEM_LENGTH, N_ACCOUNTS, CMA_LEDGER_ASSET_TYPE_BASE, NULL) ==
        CMA_LEDGER_SUCCESS);
    cma_ledger_account_id_t a = make_wallet_account(&ledger, 0x44);
    cma_amount_t amount;
    make_amount(42, &amount);
    assert(cma_ledger_deposit(&ledger, 0, a, &amount) == CMA_LEDGER_SUCCESS);
    assert(cma_ledger_fini(&ledger) == CMA_LEDGER_SUCCESS);

    // Corrupt the integrity footer (within the last bytes of the region).
    FILE *fp = fopen(path, "r+b");
    assert(fp != NULL);
    assert(fseek(fp, -128L, SEEK_END) == 0);
    unsigned char garbage[128];
    memset(garbage, 0xFF, sizeof(garbage));
    assert(fwrite(garbage, 1, sizeof(garbage), fp) == sizeof(garbage));
    assert(fclose(fp) == 0);

    assert(cma_ledger_init_single_file(&ledger, path, 0, MEM_LENGTH, N_ACCOUNTS, CMA_LEDGER_ASSET_TYPE_BASE, NULL) !=
        CMA_LEDGER_SUCCESS);

    assert(unlink(path) == 0);
    printf("%s passed\n", __FUNCTION__);
}

void test_single_uint96_wide_balances(void) {
    char path[TMPFILE_PATH_SIZE] = "/tmp/tmpXXXXXX";
    assert(create_temp_file(path, FILE_SIZE) == 0);

    cma_ledger_t ledger;
    assert(cma_ledger_init_single_file(&ledger, path, 0, MEM_LENGTH, N_ACCOUNTS, CMA_LEDGER_ASSET_TYPE_BASE, NULL) ==
        CMA_LEDGER_SUCCESS);

    // Deposit a > 64-bit amount (hi = 0x01020304, lo = 0x05060708090a0b0c) to a wallet account.
    cma_ledger_account_id_t wallet_id = make_wallet_account(&ledger, 0x55);
    cma_amount_t wide;
    make_amount_hi(0x01020304ULL, 0x05060708090a0b0cULL, &wide);
    assert(cma_ledger_deposit(&ledger, 0, wallet_id, &wide) == CMA_LEDGER_SUCCESS);

    cma_amount_t balance;
    cma_ledger_account_balance_info_t info = {0};
    assert(cma_ledger_get_balance(&ledger, 0, wallet_id, &balance, &info) == CMA_LEDGER_SUCCESS);
    assert(memcmp(balance.data, wide.data, sizeof(balance.data)) == 0);
    assert(info.balance != NULL);

    // Pin the external drive-record layout: [u64 lo (LE) | u32 hi (LE) | 20-byte address].
    const uint8_t *record = (const uint8_t *) info.balance;
    const uint8_t expected_lo[8] = {0x0c, 0x0b, 0x0a, 0x09, 0x08, 0x07, 0x06, 0x05};
    const uint8_t expected_hi[4] = {0x04, 0x03, 0x02, 0x01};
    assert(memcmp(record, expected_lo, sizeof(expected_lo)) == 0);
    assert(memcmp(record + 8, expected_hi, sizeof(expected_hi)) == 0);
    for (int i = 12; i < 31; ++i) {
        assert(record[i] == 0);
    }
    assert(record[31] == 0x55); // wallet address last byte at record offset 12 + 19

    // Supply carries the full amount.
    cma_ledger_asset_id_t asset_id = 0;
    cma_ledger_asset_type_t asset_type = CMA_LEDGER_ASSET_TYPE_BASE;
    cma_amount_t supply;
    assert(cma_ledger_retrieve_asset(&ledger, &asset_id, NULL, NULL, &supply, &asset_type, CMA_LEDGER_OP_FIND) ==
        CMA_LEDGER_SUCCESS);
    assert(memcmp(supply.data, wide.data, sizeof(supply.data)) == 0);

    // The wide balance survives a reopen.
    assert(cma_ledger_fini(&ledger) == CMA_LEDGER_SUCCESS);
    assert(cma_ledger_init_single_file(&ledger, path, 0, MEM_LENGTH, N_ACCOUNTS, CMA_LEDGER_ASSET_TYPE_BASE, NULL) ==
        CMA_LEDGER_SUCCESS);
    wallet_id = make_wallet_account(&ledger, 0x55);
    assert(cma_ledger_get_balance(&ledger, 0, wallet_id, &balance, NULL) == CMA_LEDGER_SUCCESS);
    assert(memcmp(balance.data, wide.data, sizeof(balance.data)) == 0);

    // A deposit pushing the wallet balance past 2^96-1 fails without mutating state.
    cma_amount_t huge;
    make_amount_hi(0x8000000000000000ULL, 0, &huge); // 2^127
    assert(cma_ledger_deposit(&ledger, 0, wallet_id, &huge) == CMA_LEDGER_ERROR_BALANCE_OVERFLOW);
    assert(cma_ledger_get_balance(&ledger, 0, wallet_id, &balance, NULL) == CMA_LEDGER_SUCCESS);
    assert(memcmp(balance.data, wide.data, sizeof(balance.data)) == 0);
    assert(cma_ledger_retrieve_asset(&ledger, &asset_id, NULL, NULL, &supply, &asset_type, CMA_LEDGER_OP_FIND) ==
        CMA_LEDGER_SUCCESS);
    assert(memcmp(supply.data, wide.data, sizeof(supply.data)) == 0);

    // Virtual (heap) balances are full 256-bit: the same 2^127 deposit succeeds.
    cma_ledger_account_id_t virtual_id = 0;
    cma_ledger_account_type_t virtual_type = CMA_LEDGER_ACCOUNT_TYPE_ID;
    assert(cma_ledger_retrieve_account(&ledger, &virtual_id, NULL, NULL, NULL, &virtual_type, CMA_LEDGER_OP_CREATE) ==
        CMA_LEDGER_SUCCESS);
    assert(cma_ledger_deposit(&ledger, 0, virtual_id, &huge) == CMA_LEDGER_SUCCESS);
    assert(cma_ledger_get_balance(&ledger, 0, virtual_id, &balance, NULL) == CMA_LEDGER_SUCCESS);
    assert(memcmp(balance.data, huge.data, sizeof(balance.data)) == 0);
    cma_amount_t expected_supply;
    make_amount_hi(0x8000000001020304ULL, 0x05060708090a0b0cULL, &expected_supply); // 2^127 + wide
    assert(cma_ledger_retrieve_asset(&ledger, &asset_id, NULL, NULL, &supply, &asset_type, CMA_LEDGER_OP_FIND) ==
        CMA_LEDGER_SUCCESS);
    assert(memcmp(supply.data, expected_supply.data, sizeof(supply.data)) == 0);

    // Transferring the huge virtual balance onto the wallet account exceeds its 96-bit cap:
    // the transfer fails atomically (both balances unchanged).
    assert(cma_ledger_transfer(&ledger, 0, virtual_id, wallet_id, &huge) == CMA_LEDGER_ERROR_BALANCE_OVERFLOW);
    assert(cma_ledger_get_balance(&ledger, 0, virtual_id, &balance, NULL) == CMA_LEDGER_SUCCESS);
    assert(memcmp(balance.data, huge.data, sizeof(balance.data)) == 0);
    assert(cma_ledger_get_balance(&ledger, 0, wallet_id, &balance, NULL) == CMA_LEDGER_SUCCESS);
    assert(memcmp(balance.data, wide.data, sizeof(balance.data)) == 0);

    // A small virtual -> wallet transfer still works.
    cma_amount_t small;
    make_amount(0x10, &small);
    assert(cma_ledger_transfer(&ledger, 0, virtual_id, wallet_id, &small) == CMA_LEDGER_SUCCESS);
    cma_amount_t expected;
    make_amount_hi(0x7fffffffffffffffULL, 0xfffffffffffffff0ULL, &expected); // 2^127 - 0x10
    assert(cma_ledger_get_balance(&ledger, 0, virtual_id, &balance, NULL) == CMA_LEDGER_SUCCESS);
    assert(memcmp(balance.data, expected.data, sizeof(balance.data)) == 0);
    make_amount_hi(0x01020304ULL, 0x05060708090a0b1cULL, &expected); // wide + 0x10
    assert(cma_ledger_get_balance(&ledger, 0, wallet_id, &balance, NULL) == CMA_LEDGER_SUCCESS);
    assert(memcmp(balance.data, expected.data, sizeof(balance.data)) == 0);

    assert(cma_ledger_fini(&ledger) == CMA_LEDGER_SUCCESS);
    assert(unlink(path) == 0);
    printf("%s passed\n", __FUNCTION__);
}

int main(void) {
    test_single_file_basic_and_reopen();
    test_single_buffer_withdrawable_and_virtual();
    test_single_transfer_withdraw_overflow();
    test_single_removal_and_compaction();
    test_single_reset();
    test_single_corrupted_footer();
    test_single_uint96_wide_balances();
    printf("All single-ledger tests passed!\n");
    return 0;
}
