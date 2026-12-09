/*
 * test_gpt_guard_host.c - Host ASan/UBSan test suite for WinShengGptGuard core logic
 * and REG_MULTI_SZ UpperFilters ordering.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>
#include "../src/WinShengGptCore.h"

static void build_mock_gpt_image(
    uint8_t img[GPTG_BOOT_READ_BYTES],
    uint32_t npe,
    uint64_t pelba,
    uint8_t pattern_seed)
{
    memset(img, 0, GPTG_BOOT_READ_BYTES);
    /* Protective MBR marker */
    img[510] = 0x55;
    img[511] = 0xAA;

    /* Fill LBA 2..5 partition entry array deterministically */
    uint32_t arr_bytes = npe * GPTG_ENTRY_SIZE;
    for (uint32_t i = 0; i < arr_bytes; i++) {
        img[GPTG_LBA2_OFFSET + i] = (uint8_t)((i * 37U + pattern_seed) & 0xFFU);
    }
    uint32_t pecrc = gpt_crc32_ieee(img + GPTG_LBA2_OFFSET, arr_bytes);

    /* Build LBA 1 Primary GPT Header */
    uint8_t *hdr = img + GPTG_LBA1_OFFSET;
    memcpy(hdr, "EFI PART", 8);
    gpt_wr32(hdr + 8,  0x00010000U); /* Revision 1.0 */
    gpt_wr32(hdr + 12, 92U);         /* HeaderSize */
    gpt_wr32(hdr + 16, 0U);          /* HeaderCRC32 placeholder */
    gpt_wr64(hdr + 24, 1ULL);        /* MyLBA */
    gpt_wr64(hdr + 32, 60000000ULL); /* AlternateLBA */
    gpt_wr64(hdr + 40, 6ULL);        /* FirstUsableLBA */
    gpt_wr64(hdr + 48, 59999990ULL); /* LastUsableLBA */
    gpt_wr64(hdr + 72, pelba);       /* PartitionEntryLBA */
    gpt_wr32(hdr + 80, npe);         /* NumberOfPartitionEntries */
    gpt_wr32(hdr + 84, 128U);        /* SizeOfPartitionEntry */
    gpt_wr32(hdr + 88, pecrc);       /* PartitionEntryArrayCRC32 */

    uint32_t hcrc = gpt_crc32_ieee(hdr, 92U);
    gpt_wr32(hdr + 16, hcrc);
}

static void assert_valid_gpt_lba1(const uint8_t *hdr, uint64_t expected_pelba) {
    assert(memcmp(hdr, "EFI PART", 8) == 0);
    assert(gpt_rd32(hdr + 12) == 92U);
    assert(gpt_rd64(hdr + 72) == expected_pelba);
    uint8_t copy[92];
    memcpy(copy, hdr, 92);
    uint32_t stored = gpt_rd32(copy + 16);
    gpt_wr32(copy + 16, 0U);
    assert(gpt_crc32_ieee(copy, 92U) == stored);
}

static void test_boot_self_heal_lun0_and_lun4(void) {
    uint8_t img[GPTG_BOOT_READ_BYTES];
    GPT_GUARD_CACHE cache;
    memset(&cache, 0, sizeof(cache));

    /* Case 1: Healthy LUN 0 (32 entries, pelba=2) -> no repair, cache valid */
    build_mock_gpt_image(img, 32, 2ULL, 0x11);
    uint64_t old_pelba = 0;
    uint32_t new_hcrc = 0;
    assert(gpt_guard_init_and_check_boot(img, &cache, &old_pelba, &new_hcrc) == 0);
    assert(cache.valid == 1);
    assert_valid_gpt_lba1(img + GPTG_LBA1_OFFSET, 2ULL);

    /* Case 2: Damaged LUN 0 (32 entries, pelba=5) -> repaired to pelba=2 */
    build_mock_gpt_image(img, 32, 5ULL, 0x22);
    assert(gpt_guard_init_and_check_boot(img, &cache, &old_pelba, &new_hcrc) == 1);
    assert(old_pelba == 5ULL);
    assert_valid_gpt_lba1(img + GPTG_LBA1_OFFSET, 2ULL);
    assert(gpt_rd32(img + GPTG_LBA1_OFFSET + 16) == new_hcrc);

    /* Case 3: Damaged LUN 4 (96 entries = 3 sectors, pelba=3) -> repaired to pelba=2 */
    build_mock_gpt_image(img, 96, 3ULL, 0x33);
    assert(gpt_guard_init_and_check_boot(img, &cache, &old_pelba, &new_hcrc) == 1);
    assert(old_pelba == 3ULL);
    assert_valid_gpt_lba1(img + GPTG_LBA1_OFFSET, 2ULL);

    /* Case 4: Genuinely relocated entries (pelba=5, LBA 2 corrupted / CRC mismatch) -> fail-open */
    build_mock_gpt_image(img, 32, 5ULL, 0x44);
    img[GPTG_LBA2_OFFSET] ^= 0xFFU;
    assert(gpt_guard_init_and_check_boot(img, &cache, &old_pelba, &new_hcrc) == 0);
    assert(gpt_rd64(img + GPTG_LBA1_OFFSET + 72) == 5ULL);
}

static void test_inflight_single_sector_lba1_intercept(void) {
    uint8_t img[GPTG_BOOT_READ_BYTES];
    GPT_GUARD_CACHE cache;
    memset(&cache, 0, sizeof(cache));

    /* Boot healthy LUN 0 (32 entries, pelba=2) */
    build_mock_gpt_image(img, 32, 2ULL, 0x55);
    assert(gpt_guard_init_and_check_boot(img, &cache, NULL, NULL) == 0);

    /* Simulate healthy partmgr write to LBA 1 (pelba=2): fast pre-check rejects immediately */
    uint32_t arr_bytes = 0, pecrc = 0;
    uint64_t pelba = 0;
    assert(gpt_guard_write_has_suspect_lba1(
        GPTG_LBA1_OFFSET, img + GPTG_LBA1_OFFSET, GPTG_SECTOR_SIZE,
        &arr_bytes, &pecrc, &pelba) == 0);

    /* Simulate buggy Win11 26H2 partmgr.sys write to LBA 1 with pelba=5 */
    uint8_t caller_buf[GPTG_SECTOR_SIZE];
    memcpy(caller_buf, img + GPTG_LBA1_OFFSET, GPTG_SECTOR_SIZE);
    gpt_wr64(caller_buf + 72, 5ULL);
    gpt_wr32(caller_buf + 16, 0U);
    gpt_wr32(caller_buf + 16, gpt_crc32_ieee(caller_buf, 92U));

    uint8_t caller_snapshot[GPTG_SECTOR_SIZE];
    memcpy(caller_snapshot, caller_buf, GPTG_SECTOR_SIZE);

    assert(gpt_guard_write_has_suspect_lba1(
        GPTG_LBA1_OFFSET, caller_buf, GPTG_SECTOR_SIZE,
        &arr_bytes, &pecrc, &pelba) == 1);
    assert(pelba == 5ULL);
    assert(arr_bytes == 32U * 128U);
    assert(gpt_guard_verify_crc_for_write(
        &cache, GPTG_LBA1_OFFSET, caller_buf, GPTG_SECTOR_SIZE,
        arr_bytes, pecrc) == 1);

    /* Apply patch to shadow buffer; verify caller_buf is untouched */
    uint8_t shadow_buf[GPTG_SECTOR_SIZE];
    memcpy(shadow_buf, caller_buf, GPTG_SECTOR_SIZE);
    uint32_t new_hcrc = 0;
    assert(gpt_guard_apply_patch_to_shadow(
        shadow_buf, GPTG_LBA1_OFFSET, GPTG_SECTOR_SIZE, &new_hcrc) == 1);
    assert_valid_gpt_lba1(shadow_buf, 2ULL);
    assert(memcmp(caller_buf, caller_snapshot, GPTG_SECTOR_SIZE) == 0);
}

static void test_cache_update_then_bad_lba1_write(void) {
    uint8_t img[GPTG_BOOT_READ_BYTES];
    GPT_GUARD_CACHE cache;
    memset(&cache, 0, sizeof(cache));

    /* Boot LUN 4 (96 entries = 3 sectors = 12288 bytes) */
    build_mock_gpt_image(img, 96, 2ULL, 0x66);
    assert(gpt_guard_init_and_check_boot(img, &cache, NULL, NULL) == 0);

    /* Step 1: OS updates partition entry sector LBA 3 (offset 12288, len 4096) */
    uint8_t new_lba3[GPTG_SECTOR_SIZE];
    for (uint32_t i = 0; i < GPTG_SECTOR_SIZE; i++) new_lba3[i] = (uint8_t)(0xA0U + (i & 0x1FU));
    assert(gpt_guard_update_cache_from_write(&cache, 12288ULL, new_lba3, GPTG_SECTOR_SIZE) == 1);

    /* Compute new expected PartitionEntryArrayCRC32 across updated LBA 2..4 */
    memcpy(img + 12288, new_lba3, GPTG_SECTOR_SIZE);
    uint32_t new_pecrc = gpt_crc32_ieee(img + GPTG_LBA2_OFFSET, 96U * 128U);

    /* Step 2: partmgr.sys writes LBA 1 with new_pecrc AND buggy pelba=3 */
    uint8_t bad_lba1[GPTG_SECTOR_SIZE];
    memcpy(bad_lba1, img + GPTG_LBA1_OFFSET, GPTG_SECTOR_SIZE);
    gpt_wr64(bad_lba1 + 72, 3ULL);
    gpt_wr32(bad_lba1 + 88, new_pecrc);
    gpt_wr32(bad_lba1 + 16, 0U);
    gpt_wr32(bad_lba1 + 16, gpt_crc32_ieee(bad_lba1, 92U));

    uint32_t arr_bytes = 0, pecrc = 0;
    uint64_t pelba = 0;
    assert(gpt_guard_write_has_suspect_lba1(
        GPTG_LBA1_OFFSET, bad_lba1, GPTG_SECTOR_SIZE, &arr_bytes, &pecrc, &pelba) == 1);
    assert(gpt_guard_verify_crc_for_write(
        &cache, GPTG_LBA1_OFFSET, bad_lba1, GPTG_SECTOR_SIZE, arr_bytes, pecrc) == 1);
}

static void test_multisector_lba0_5_combined_write(void) {
    uint8_t old_img[GPTG_BOOT_READ_BYTES];
    uint8_t new_img[GPTG_BOOT_READ_BYTES];
    GPT_GUARD_CACHE cache;
    memset(&cache, 0, sizeof(cache));

    /* Boot with old partition table */
    build_mock_gpt_image(old_img, 96, 2ULL, 0x01);
    assert(gpt_guard_init_and_check_boot(old_img, &cache, NULL, NULL) == 0);

    /* Combined write covering LBA 0..5 with NEW LBA 2..4 AND buggy pelba=3 in LBA 1 */
    build_mock_gpt_image(new_img, 96, 3ULL, 0x99);
    uint32_t arr_bytes = 0, pecrc = 0;
    uint64_t pelba = 0;
    assert(gpt_guard_write_has_suspect_lba1(
        0ULL, new_img, GPTG_BOOT_READ_BYTES, &arr_bytes, &pecrc, &pelba) == 1);
    /* Must verify CRC against NEW LBA 2..4 inside the write buffer (NOT stale cache)! */
    assert(gpt_guard_verify_crc_for_write(
        &cache, 0ULL, new_img, GPTG_BOOT_READ_BYTES, arr_bytes, pecrc) == 1);

    /* Also test partial overlap: write covers LBA 1..2 only (offset 4096, len 8192)
     * while LBA 3..4 come from cache! */
    uint8_t combo[2 * GPTG_SECTOR_SIZE];
    memcpy(combo, old_img + GPTG_LBA1_OFFSET, 2 * GPTG_SECTOR_SIZE);
    /* Mutate LBA 2 inside combo */
    combo[GPTG_SECTOR_SIZE + 10] ^= 0x5AU;
    uint8_t expected_arr[96 * 128];
    memcpy(expected_arr, old_img + GPTG_LBA2_OFFSET, sizeof(expected_arr));
    expected_arr[10] ^= 0x5AU;
    uint32_t combo_pecrc = gpt_crc32_ieee(expected_arr, sizeof(expected_arr));
    gpt_wr64(combo + 72, 3ULL);
    gpt_wr32(combo + 88, combo_pecrc);
    gpt_wr32(combo + 16, 0U);
    gpt_wr32(combo + 16, gpt_crc32_ieee(combo, 92U));

    assert(gpt_guard_write_has_suspect_lba1(
        GPTG_LBA1_OFFSET, combo, sizeof(combo), &arr_bytes, &pecrc, &pelba) == 1);
    assert(gpt_guard_verify_crc_for_write(
        &cache, GPTG_LBA1_OFFSET, combo, sizeof(combo), arr_bytes, pecrc) == 1);

    uint8_t shadow[2 * GPTG_SECTOR_SIZE];
    memcpy(shadow, combo, sizeof(combo));
    assert(gpt_guard_apply_patch_to_shadow(shadow, GPTG_LBA1_OFFSET, sizeof(shadow), NULL) == 1);
    assert_valid_gpt_lba1(shadow, 2ULL);
    /* Ensure LBA 2 payload inside shadow buffer was preserved byte-for-byte */
    assert(memcmp(shadow + GPTG_SECTOR_SIZE, combo + GPTG_SECTOR_SIZE, GPTG_SECTOR_SIZE) == 0);
}

static void test_fail_open_edge_cases(void) {
    uint8_t img[GPTG_BOOT_READ_BYTES];
    GPT_GUARD_CACHE invalid_cache;
    memset(&invalid_cache, 0, sizeof(invalid_cache));

    build_mock_gpt_image(img, 32, 5ULL, 0x77);
    uint32_t arr_bytes = 0, pecrc = 0;
    uint64_t pelba = 0;
    assert(gpt_guard_write_has_suspect_lba1(
        GPTG_LBA1_OFFSET, img + GPTG_LBA1_OFFSET, GPTG_SECTOR_SIZE,
        &arr_bytes, &pecrc, &pelba) == 1);
    /* Cache invalid & write does not carry LBA 2 -> fail-open (returns 0) */
    assert(gpt_guard_verify_crc_for_write(
        &invalid_cache, GPTG_LBA1_OFFSET, img + GPTG_LBA1_OFFSET, GPTG_SECTOR_SIZE,
        arr_bytes, pecrc) == 0);

    /* Cache invalid BUT write carries full LBA 1..2 (32 entries = 4096 bytes) -> CAN verify! */
    assert(gpt_guard_verify_crc_for_write(
        &invalid_cache, GPTG_LBA1_OFFSET, img + GPTG_LBA1_OFFSET, 2 * GPTG_SECTOR_SIZE,
        arr_bytes, pecrc) == 1);

    /* Overflow-safe range checks */
    assert(gpt_guard_range_overlaps(UINT64_MAX - 10ULL, 100U, GPTG_LBA1_OFFSET, GPTG_LBA5_END) == 0);
    assert(gpt_guard_range_overlaps(0ULL, 4096U, GPTG_LBA1_OFFSET, GPTG_LBA5_END) == 0);
    assert(gpt_guard_range_overlaps(24576ULL, 4096U, GPTG_LBA1_OFFSET, GPTG_LBA5_END) == 0);
    assert(gpt_guard_range_overlaps(4096ULL, 4096U, GPTG_LBA1_OFFSET, GPTG_LBA5_END) == 1);
    assert(gpt_guard_range_overlaps(20480ULL, 4096U, GPTG_LBA1_OFFSET, GPTG_LBA5_END) == 1);

    /* Partial write not covering full 92-byte header -> fail-open */
    assert(gpt_guard_write_has_suspect_lba1(
        GPTG_LBA1_OFFSET, img + GPTG_LBA1_OFFSET, 64U, &arr_bytes, &pecrc, &pelba) == 0);
    assert(gpt_guard_write_has_suspect_lba1(
        GPTG_LBA1_OFFSET + 4ULL, img + GPTG_LBA1_OFFSET + 4U, 4092U, &arr_bytes, &pecrc, &pelba) == 0);

    /* Non-GPT sector -> rejected */
    uint8_t zeros[GPTG_SECTOR_SIZE];
    memset(zeros, 0, sizeof(zeros));
    assert(gpt_guard_write_has_suspect_lba1(
        GPTG_LBA1_OFFSET, zeros, sizeof(zeros), &arr_bytes, &pecrc, &pelba) == 0);
}

static uint32_t build_u16_msz(uint16_t *dst, const char *const *items, size_t count) {
    uint32_t p = 0;
    for (size_t i = 0; i < count; i++) {
        for (size_t j = 0; items[i][j]; j++) dst[p++] = (uint16_t)(uint8_t)items[i][j];
        dst[p++] = 0;
    }
    if (p == 0) dst[p++] = 0;
    dst[p++] = 0;
    return p;
}

static void assert_u16_msz_eq(
    const uint16_t *actual, uint32_t actual_len,
    const char *const *expected, size_t exp_count)
{
    uint16_t exp_buf[512];
    uint32_t exp_len = build_u16_msz(exp_buf, expected, exp_count);
    assert(actual_len == exp_len);
    assert(memcmp(actual, exp_buf, exp_len * sizeof(uint16_t)) == 0);
}

static void test_upper_filters_ordering(void) {
    uint16_t in[512], out[512];
    uint32_t in_len = 0, out_len = 0;

    /* Case 1: Standard Windows ["partmgr"] -> ["WinShengGptGuard", "partmgr"] */
    const char *c1_in[]  = { "partmgr" };
    const char *c1_exp[] = { "WinShengGptGuard", "partmgr" };
    in_len = build_u16_msz(in, c1_in, 1);
    assert(gpt_guard_splice_upper_filters_u16(in, in_len, 0, out, 512, &out_len) == 1);
    assert_u16_msz_eq(out, out_len, c1_exp, 2);

    /* Case 2: Existing third-party filters before & after partmgr preserved! */
    const char *c2_in[]  = { "LowFilt", "PartMgr", "TopFilt" };
    const char *c2_exp[] = { "LowFilt", "WinShengGptGuard", "PartMgr", "TopFilt" };
    in_len = build_u16_msz(in, c2_in, 3);
    assert(gpt_guard_splice_upper_filters_u16(in, in_len, 0, out, 512, &out_len) == 1);
    assert_u16_msz_eq(out, out_len, c2_exp, 4);

    /* Case 3: Misplaced WinShengGptGuard AFTER partmgr (e.g. bad INF append) gets moved BEFORE partmgr! */
    const char *c3_in[]  = { "partmgr", "winshenggptguard", "OtherFilt" };
    const char *c3_exp[] = { "WinShengGptGuard", "partmgr", "OtherFilt" };
    in_len = build_u16_msz(in, c3_in, 3);
    assert(gpt_guard_splice_upper_filters_u16(in, in_len, 0, out, 512, &out_len) == 1);
    assert_u16_msz_eq(out, out_len, c3_exp, 3);

    /* Case 4: Idempotent re-install */
    in_len = out_len;
    memcpy(in, out, in_len * sizeof(uint16_t));
    assert(gpt_guard_splice_upper_filters_u16(in, in_len, 0, out, 512, &out_len) == 1);
    assert_u16_msz_eq(out, out_len, c3_exp, 3);

    /* Case 5: Uninstall removes WinShengGptGuard cleanly, keeping partmgr + OtherFilt */
    const char *c5_exp[] = { "partmgr", "OtherFilt" };
    in_len = out_len;
    memcpy(in, out, in_len * sizeof(uint16_t));
    assert(gpt_guard_splice_upper_filters_u16(in, in_len, 1, out, 512, &out_len) == 1);
    assert_u16_msz_eq(out, out_len, c5_exp, 2);

    /* Case 6: Empty input on install -> ["WinShengGptGuard"] */
    const char *c6_exp[] = { "WinShengGptGuard" };
    assert(gpt_guard_splice_upper_filters_u16(NULL, 0, 0, out, 512, &out_len) == 1);
    assert_u16_msz_eq(out, out_len, c6_exp, 1);

    /* Case 7: Uninstall from ["WinShengGptGuard"] -> empty REG_MULTI_SZ "\0\0" */
    in_len = out_len;
    memcpy(in, out, in_len * sizeof(uint16_t));
    assert(gpt_guard_splice_upper_filters_u16(in, in_len, 1, out, 512, &out_len) == 1);
    assert(out_len == 2 && out[0] == 0 && out[1] == 0);
}

int main(void) {
    test_boot_self_heal_lun0_and_lun4();
    test_inflight_single_sector_lba1_intercept();
    test_cache_update_then_bad_lba1_write();
    test_multisector_lba0_5_combined_write();
    test_fail_open_edge_cases();
    test_upper_filters_ordering();
    printf("[PASS] All WinShengGptGuard host tests passed!\n");
    return 0;
}
