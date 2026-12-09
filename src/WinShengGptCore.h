/*
 * WinShengGptCore.h - Shared pure-C logic for WinShengGptGuard (Disk Class Upper Filter)
 * and WinShengGptFix (WinPE / Windows CLI tool).
 *
 * Freestanding, zero OS/CRT dependencies: compiles cleanly in ARM64 kernel-mode WDM,
 * ARM64 Win32 user-mode, and host macOS/Linux ASan+UBSan unit tests.
 *
 * Root cause guarded:
 *   On Xiaomi Pad 6S Pro (SM8550, 4K-sector UFS 4.0 LUN 0..5), Primary GPT starts at
 *   LBA 1 with PartitionEntryLBA = 2 and FirstUsableLBA = 6 (32 or 96 entries occupying
 *   1..3 sectors inside LBA 2..5). Windows 11 26H2 partmgr.sys rewrites LBA 1 with
 *   PartitionEntryLBA = FirstUsableLBA - EntrySectors (5 or 3) WITHOUT moving the
 *   partition entries out of LBA 2, causing Qualcomm XBL Primary GPT CRC32 failure
 *   and EDL 9008 on reboot.
 */
#ifndef WINSHENG_GPT_CORE_H
#define WINSHENG_GPT_CORE_H

#include <stdint.h>
#include <stddef.h>

#define GPTG_SECTOR_SIZE        4096U
#define GPTG_LBA1_OFFSET        4096ULL
#define GPTG_LBA1_END           8192ULL
#define GPTG_LBA2_OFFSET        8192ULL
#define GPTG_LBA5_END           24576ULL
#define GPTG_CACHE_BYTES        (4U * GPTG_SECTOR_SIZE)   /* 16384 bytes: LBA 2..5 */
#define GPTG_BOOT_READ_BYTES    (6U * GPTG_SECTOR_SIZE)   /* 24576 bytes: LBA 0..5 */

#define GPTG_HEADER_SIZE        92U
#define GPTG_ENTRY_SIZE         128U
#define GPTG_MAX_ENTRIES        128U
#define GPTG_EXPECTED_PELBA     2ULL

#define GPTG_BUS_TYPE_UFS       19U /* STORAGE_BUS_TYPE::BusTypeUfs (0x13) */

/* Control device IOCTL: METHOD_BUFFERED | FILE_ANY_ACCESS on FILE_DEVICE_UNKNOWN (0x8000) */
#define IOCTL_GPTGUARD_GET_STATUS 0x80002400UL
#define GPTGUARD_STATUS_VERSION   1U
#define GPTGUARD_MAX_DISKS        16U

typedef struct _GPTGUARD_DISK_STAT {
    uint32_t active;
    uint32_t bus_type;
    uint32_t bytes_per_sector;
    uint32_t is_ufs_4k;
    uint32_t cache_valid;
    uint32_t boot_healed;
    uint32_t intercept_count;
    uint32_t lba1_writes_seen;
    uint32_t lba2_5_updates;
    uint32_t last_new_hcrc;
    uint32_t usage_paging;
    uint32_t usage_hiber;
    uint32_t usage_dump;
    uint32_t device_flags;
    uint64_t boot_old_pelba;
    uint64_t last_old_pelba;
} GPTGUARD_DISK_STAT;

typedef struct _GPTGUARD_STATUS_OUT {
    uint32_t version;
    uint32_t attached_disks;
    uint32_t ufs_4k_disks;
    uint32_t passthrough_disks;
    uint32_t boot_heals;
    uint32_t total_intercepts;
    uint32_t lba1_writes_seen;
    uint32_t fail_open_events;
    GPTGUARD_DISK_STAT disks[GPTGUARD_MAX_DISKS];
} GPTGUARD_STATUS_OUT;

typedef struct _GPT_GUARD_CACHE {
    uint8_t lba2_5[GPTG_CACHE_BYTES];
    uint8_t valid;
    uint8_t _pad[7];
} GPT_GUARD_CACHE;

static inline uint32_t gpt_rd32(const uint8_t *p) {
    return (uint32_t)p[0]
         | ((uint32_t)p[1] << 8)
         | ((uint32_t)p[2] << 16)
         | ((uint32_t)p[3] << 24);
}

static inline uint64_t gpt_rd64(const uint8_t *p) {
    return (uint64_t)gpt_rd32(p) | ((uint64_t)gpt_rd32(p + 4) << 32);
}

static inline void gpt_wr32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFU);
    p[1] = (uint8_t)((v >> 8) & 0xFFU);
    p[2] = (uint8_t)((v >> 16) & 0xFFU);
    p[3] = (uint8_t)((v >> 24) & 0xFFU);
}

static inline void gpt_wr64(uint8_t *p, uint64_t v) {
    gpt_wr32(p, (uint32_t)(v & 0xFFFFFFFFU));
    gpt_wr32(p + 4, (uint32_t)(v >> 32));
}

static inline uint32_t gpt_crc32_update(uint32_t crc, const uint8_t *data, uint32_t len) {
    for (uint32_t i = 0; i < len; i++) {
        crc ^= data[i];
        for (int b = 0; b < 8; b++) {
            uint32_t mask = (uint32_t)(-(int32_t)(crc & 1U));
            crc = (crc >> 1) ^ (0xEDB88320U & mask);
        }
    }
    return crc;
}

static inline uint32_t gpt_crc32_ieee(const uint8_t *data, uint32_t len) {
    return ~gpt_crc32_update(0xFFFFFFFFU, data, len);
}

static inline void gpt_mem_copy(uint8_t *dst, const uint8_t *src, size_t len) {
    for (size_t i = 0; i < len; i++) dst[i] = src[i];
}

/*
 * Validate GPT Primary Header shape at `hdr` (must have >= 92 readable bytes).
 * Returns 1 if header matches the SM8550 4K UFS GPT geometry constraints, else 0.
 */
static inline int gpt_guard_header_precheck(
    const uint8_t *hdr,
    uint32_t *out_arr_bytes,
    uint32_t *out_pecrc,
    uint64_t *out_pelba)
{
    if (!hdr) return 0;
    if (hdr[0] != 'E' || hdr[1] != 'F' || hdr[2] != 'I' || hdr[3] != ' ' ||
        hdr[4] != 'P' || hdr[5] != 'A' || hdr[6] != 'R' || hdr[7] != 'T') {
        return 0;
    }
    uint32_t hsz   = gpt_rd32(hdr + 12);
    uint64_t pelba = gpt_rd64(hdr + 72);
    uint32_t npe   = gpt_rd32(hdr + 80);
    uint32_t pesz  = gpt_rd32(hdr + 84);
    uint32_t pecrc = gpt_rd32(hdr + 88);

    if (hsz != GPTG_HEADER_SIZE || pesz != GPTG_ENTRY_SIZE ||
        npe == 0U || npe > GPTG_MAX_ENTRIES) {
        return 0;
    }
    uint32_t arr_bytes = npe * pesz;
    if (arr_bytes > GPTG_CACHE_BYTES) {
        return 0;
    }
    if (out_arr_bytes) *out_arr_bytes = arr_bytes;
    if (out_pecrc)     *out_pecrc     = pecrc;
    if (out_pelba)     *out_pelba     = pelba;
    return 1;
}

/*
 * Patch a 92-byte GPT Primary Header in place: set PartitionEntryLBA = 2 and
 * recompute the 92-byte HeaderCRC32.
 */
static inline uint32_t gpt_guard_patch_header_inplace(uint8_t *hdr) {
    gpt_wr64(hdr + 72, GPTG_EXPECTED_PELBA);
    gpt_wr32(hdr + 16, 0U);
    uint32_t new_hcrc = gpt_crc32_ieee(hdr, GPTG_HEADER_SIZE);
    gpt_wr32(hdr + 16, new_hcrc);
    return new_hcrc;
}

/*
 * Initialize the LBA 2..5 cache from a 24 KiB boot read (LBA 0..5) and perform
 * boot-time self-heal if on-disk LBA 1 is already damaged (pelba != 2 while
 * LBA 2..5 matches PartitionEntryArrayCRC32).
 *
 * Returns 1 if LBA 1 inside `lba0_5` was repaired (caller should write
 * `lba0_5 + 4096` back to disk offset 4096), or 0 if no repair was needed.
 */
static inline int gpt_guard_init_and_check_boot(
    uint8_t lba0_5[GPTG_BOOT_READ_BYTES],
    GPT_GUARD_CACHE *cache,
    uint64_t *out_old_pelba,
    uint32_t *out_new_hcrc)
{
    if (!lba0_5 || !cache) return 0;
    gpt_mem_copy(cache->lba2_5, lba0_5 + GPTG_LBA2_OFFSET, GPTG_CACHE_BYTES);
    cache->valid = 1U;

    uint8_t *hdr = lba0_5 + GPTG_LBA1_OFFSET;
    uint32_t arr_bytes = 0U, pecrc = 0U;
    uint64_t pelba = 0ULL;
    if (!gpt_guard_header_precheck(hdr, &arr_bytes, &pecrc, &pelba)) {
        return 0;
    }
    if (pelba == GPTG_EXPECTED_PELBA) {
        return 0;
    }
    uint32_t crc_at_2 = gpt_crc32_ieee(cache->lba2_5, arr_bytes);
    if (crc_at_2 != pecrc) {
        return 0;
    }
    uint32_t new_hcrc = gpt_guard_patch_header_inplace(hdr);
    if (out_old_pelba) *out_old_pelba = pelba;
    if (out_new_hcrc)  *out_new_hcrc  = new_hcrc;
    return 1;
}

/*
 * Overflow-safe check whether [start, start + len) overlaps [rstart, rend).
 */
static inline int gpt_guard_range_overlaps(
    uint64_t start, uint32_t len, uint64_t rstart, uint64_t rend)
{
    if (len == 0U || start > (UINT64_MAX - (uint64_t)len)) return 0;
    uint64_t end = start + (uint64_t)len;
    return (start < rend && end > rstart) ? 1 : 0;
}

/*
 * Update the LBA 2..5 cache when a write overlaps [8192, 24576).
 * Returns 1 if cache contents were updated, 0 otherwise.
 */
static inline int gpt_guard_update_cache_from_write(
    GPT_GUARD_CACHE *cache,
    uint64_t byte_off,
    const uint8_t *buf,
    uint32_t len)
{
    if (!cache || !buf || len == 0U || byte_off > (UINT64_MAX - (uint64_t)len)) {
        return 0;
    }
    uint64_t end = byte_off + (uint64_t)len;
    if (byte_off >= GPTG_LBA5_END || end <= GPTG_LBA2_OFFSET) {
        return 0;
    }
    uint64_t ov_start = (byte_off > GPTG_LBA2_OFFSET) ? byte_off : GPTG_LBA2_OFFSET;
    uint64_t ov_end   = (end < GPTG_LBA5_END) ? end : GPTG_LBA5_END;
    size_t copy_len   = (size_t)(ov_end - ov_start);

    if (!cache->valid) {
        /* Only mark valid if this write populates the entire 16 KiB LBA 2..5 cache. */
        if (ov_start != GPTG_LBA2_OFFSET || ov_end != GPTG_LBA5_END) {
            return 0;
        }
        cache->valid = 1U;
    }
    gpt_mem_copy(
        cache->lba2_5 + (size_t)(ov_start - GPTG_LBA2_OFFSET),
        buf + (size_t)(ov_start - byte_off),
        copy_len);
    return 1;
}

/*
 * O(1) fast pre-check (callable BEFORE acquiring spinlock or computing CRC32):
 * Returns 1 ONLY if the write covers the 92-byte Primary GPT header at offset 4096,
 * has a valid SM8550 GPT header shape, and has PartitionEntryLBA != 2.
 */
static inline int gpt_guard_write_has_suspect_lba1(
    uint64_t byte_off,
    const uint8_t *buf,
    uint32_t len,
    uint32_t *out_arr_bytes,
    uint32_t *out_pecrc,
    uint64_t *out_pelba)
{
    if (!buf || len == 0U || byte_off > (UINT64_MAX - (uint64_t)len)) {
        return 0;
    }
    uint64_t end = byte_off + (uint64_t)len;
    if (byte_off > GPTG_LBA1_OFFSET || end < (GPTG_LBA1_OFFSET + GPTG_HEADER_SIZE)) {
        return 0;
    }
    const uint8_t *hdr = buf + (size_t)(GPTG_LBA1_OFFSET - byte_off);
    uint32_t arr_bytes = 0U, pecrc = 0U;
    uint64_t pelba = 0ULL;
    if (!gpt_guard_header_precheck(hdr, &arr_bytes, &pecrc, &pelba)) {
        return 0;
    }
    if (pelba == GPTG_EXPECTED_PELBA) {
        return 0;
    }
    if (out_arr_bytes) *out_arr_bytes = arr_bytes;
    if (out_pecrc)     *out_pecrc     = pecrc;
    if (out_pelba)     *out_pelba     = pelba;
    return 1;
}

/*
 * Verify PartitionEntryArrayCRC32 against effective LBA 2..5 contents (overlaying
 * any [8192, 8192 + arr_bytes) bytes carried by the current write onto `cache->lba2_5`).
 * Zero heap/stack 16 KiB copy: streams CRC32 across at most 3 contiguous slices.
 * Fail-open: returns 0 if any required cached slice is invalid or CRC mismatches.
 */
static inline int gpt_guard_verify_crc_for_write(
    const GPT_GUARD_CACHE *cache,
    uint64_t byte_off,
    const uint8_t *buf,
    uint32_t len,
    uint32_t arr_bytes,
    uint32_t expected_pecrc)
{
    if (!buf || arr_bytes == 0U || arr_bytes > GPTG_CACHE_BYTES ||
        byte_off > (UINT64_MAX - (uint64_t)len)) {
        return 0;
    }
    uint64_t a  = GPTG_LBA2_OFFSET;
    uint64_t b  = GPTG_LBA2_OFFSET + (uint64_t)arr_bytes;
    uint64_t ws = byte_off;
    uint64_t we = byte_off + (uint64_t)len;

    uint64_t os = (ws > a) ? ws : a;
    uint64_t oe = (we < b) ? we : b;

    uint32_t crc = 0xFFFFFFFFU;
    if (os >= oe) {
        /* Write does not overlap [8192, 8192 + arr_bytes); rely entirely on cache. */
        if (!cache || !cache->valid) return 0;
        crc = gpt_crc32_update(crc, cache->lba2_5, arr_bytes);
    } else {
        /* Slice 1: [a, os) from cache */
        if (os > a) {
            if (!cache || !cache->valid) return 0;
            crc = gpt_crc32_update(crc, cache->lba2_5, (uint32_t)(os - a));
        }
        /* Slice 2: [os, oe) from current write buffer */
        crc = gpt_crc32_update(crc, buf + (size_t)(os - ws), (uint32_t)(oe - os));
        /* Slice 3: [oe, b) from cache */
        if (oe < b) {
            if (!cache || !cache->valid) return 0;
            crc = gpt_crc32_update(
                crc,
                cache->lba2_5 + (size_t)(oe - a),
                (uint32_t)(b - oe));
        }
    }
    return ((~crc) == expected_pecrc) ? 1 : 0;
}

/*
 * Apply the pelba=2 + HeaderCRC32 fix inside a caller-allocated shadow buffer
 * corresponding to disk write [byte_off, byte_off + len).
 */
static inline int gpt_guard_apply_patch_to_shadow(
    uint8_t *shadow_buf,
    uint64_t byte_off,
    uint32_t len,
    uint32_t *out_new_hcrc)
{
    if (!shadow_buf || len == 0U || byte_off > (UINT64_MAX - (uint64_t)len)) {
        return 0;
    }
    uint64_t end = byte_off + (uint64_t)len;
    if (byte_off > GPTG_LBA1_OFFSET || end < (GPTG_LBA1_OFFSET + GPTG_HEADER_SIZE)) {
        return 0;
    }
    uint8_t *hdr = shadow_buf + (size_t)(GPTG_LBA1_OFFSET - byte_off);
    uint32_t new_hcrc = gpt_guard_patch_header_inplace(hdr);
    if (out_new_hcrc) *out_new_hcrc = new_hcrc;
    return 1;
}

/*
 * Pure-C UTF-16 REG_MULTI_SZ splicer for DiskDrive UpperFilters ordering.
 *
 * - Removes any existing occurrences of "WinShengGptGuard" (case-insensitive).
 * - If remove_only == 0: inserts "WinShengGptGuard" strictly BEFORE the first
 *   occurrence of "partmgr" (case-insensitive), or at index 0 if "partmgr" is
 *   absent, while preserving all other existing filter entries verbatim.
 * - If remove_only != 0: removes "WinShengGptGuard" and preserves everything else.
 * - Always produces a properly double-NUL-terminated REG_MULTI_SZ.
 *
 * Returns 1 on success (setting *out_wchars including the trailing double NUL),
 * or 0 on buffer overflow / invalid arguments.
 */
static inline int gpt_u16_ieq_ascii(const uint16_t *w, size_t wlen, const char *ascii) {
    size_t i = 0;
    while (i < wlen && ascii[i]) {
        uint16_t a = w[i];
        uint16_t b = (uint16_t)(uint8_t)ascii[i];
        if (a >= 'A' && a <= 'Z') a = (uint16_t)(a + ('a' - 'A'));
        if (b >= 'A' && b <= 'Z') b = (uint16_t)(b + ('a' - 'A'));
        if (a != b) return 0;
        i++;
    }
    return (i == wlen && ascii[i] == 0) ? 1 : 0;
}

static inline int gpt_u16_append_ascii_z(
    uint16_t *out, uint32_t cap, uint32_t *pos, const char *s)
{
    uint32_t p = *pos;
    for (size_t i = 0; s[i]; i++) {
        if (p + 2U > cap) return 0;
        out[p++] = (uint16_t)(uint8_t)s[i];
    }
    if (p + 1U > cap) return 0;
    out[p++] = 0U;
    *pos = p;
    return 1;
}

static inline int gpt_u16_append_slice_z(
    uint16_t *out, uint32_t cap, uint32_t *pos, const uint16_t *src, size_t len)
{
    uint32_t p = *pos;
    if (len > (size_t)(cap - p) || (p + (uint32_t)len + 1U) > cap) return 0;
    for (size_t i = 0; i < len; i++) out[p++] = src[i];
    out[p++] = 0U;
    *pos = p;
    return 1;
}

static inline int gpt_guard_splice_upper_filters_u16(
    const uint16_t *in_msz,
    uint32_t in_wchars,
    int remove_only,
    uint16_t *out_msz,
    uint32_t out_cap_wchars,
    uint32_t *out_wchars)
{
    if (!out_msz || out_cap_wchars < 2U || !out_wchars) return 0;

    static const char kGuard[]   = "WinShengGptGuard";
    static const char kPartmgr[] = "partmgr";

    /* Pass 1: check whether "partmgr" exists among non-guard entries */
    int has_partmgr = 0;
    if (in_msz && in_wchars > 0U) {
        uint32_t idx = 0U;
        while (idx < in_wchars && in_msz[idx] != 0U) {
            uint32_t start = idx;
            while (idx < in_wchars && in_msz[idx] != 0U) idx++;
            size_t slen = (size_t)(idx - start);
            if (gpt_u16_ieq_ascii(in_msz + start, slen, kPartmgr)) {
                has_partmgr = 1;
            }
            if (idx < in_wchars) idx++; /* skip NUL */
        }
    }

    uint32_t opos = 0U;
    int inserted = 0;

    /* If installing and partmgr is not present, place WinShengGptGuard at index 0 */
    if (!remove_only && !has_partmgr) {
        if (!gpt_u16_append_ascii_z(out_msz, out_cap_wchars, &opos, kGuard)) return 0;
        inserted = 1;
    }

    /* Pass 2: emit all non-guard entries in original order, inserting guard right before partmgr */
    if (in_msz && in_wchars > 0U) {
        uint32_t idx = 0U;
        while (idx < in_wchars && in_msz[idx] != 0U) {
            uint32_t start = idx;
            while (idx < in_wchars && in_msz[idx] != 0U) idx++;
            size_t slen = (size_t)(idx - start);
            if (idx < in_wchars) idx++; /* skip NUL */

            if (gpt_u16_ieq_ascii(in_msz + start, slen, kGuard)) {
                continue; /* deduplicate */
            }
            if (!remove_only && !inserted &&
                gpt_u16_ieq_ascii(in_msz + start, slen, kPartmgr)) {
                if (!gpt_u16_append_ascii_z(out_msz, out_cap_wchars, &opos, kGuard)) return 0;
                inserted = 1;
            }
            if (!gpt_u16_append_slice_z(out_msz, out_cap_wchars, &opos, in_msz + start, slen)) {
                return 0;
            }
        }
    }

    /* Final double-NUL termination */
    if (opos == 0U) {
        if (out_cap_wchars < 2U) return 0;
        out_msz[opos++] = 0U;
        out_msz[opos++] = 0U;
    } else {
        if (opos + 1U > out_cap_wchars) return 0;
        out_msz[opos++] = 0U;
    }
    *out_wchars = opos;
    return 1;
}

#endif /* WINSHENG_GPT_CORE_H */
