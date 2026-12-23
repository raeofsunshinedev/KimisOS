#!/usr/bin/env python3
"""Deterministic QEMU regression test for FAT32 driver and issue #128.

Compiles the real src/kmodules/fs_driver.c into a freestanding 32-bit x86
kernel image backed by a guard-page heap allocator and an in-memory block
device with I/O telemetry to verify:

Issue #128 (dirent_writeback and fat32_write):
  1. Cluster size > 4 KiB (8 KiB, 2 pages) with dirent_offset >= 128 allocates
     2 pages, does not overflow guard pages, reads/writes exact 8192 bytes,
     updates only the target dirent, frees its buffer, and returns 0.
  2. Cluster size < 4 KiB (512 B and 2048 B) allocates 1 page, reads/writes
     exact cluster_size_bytes (never 4096), leaves adjacent clusters untouched,
     frees its buffer, and returns 0.
  3. Standard 4 KiB clusters read/write exact 4096 bytes, free buffer, return 0.
  4. Multi-cluster directory dirent writeback walks the FAT chain to the target
     cluster and updates the right entry without modifying earlier clusters.
  5. Cluster chain validation rejects invalid starting clusters, FAT32_EOC_MIN
     (0x0FFFFFF8) at intermediate and final steps, and cluster 0/1; root dir
     (dirent_cluster == 0) returns 0 as a no-op with zero I/O.
  6. 64-bit cluster_offset_bytes arithmetic preserves offsets above 4 GiB.
  7. malloc() failure returns -1 safely (no deref, no I/O) and fat32_write()
     propagates dirent_writeback() failure by returning -1.
  8. Repeated dirent_writeback() and fat32_write() calls leak 0 pages.

General FAT32 behavior:
  9. fat32_mount() rejects malformed BPBs without leaking; valid mount and
     fat32_unmount() flush dirty FAT cache and release mount resources.
 10. fat32_open(), fat32_stat(), and fat32_readdir() handle 8.3 short names,
     long filenames (LFN), subdirectories, deleted (0xE5) entries, volume IDs,
     and offset/count pagination.
 11. fat32_create(), fat32_write(), and fat32_read() support creating 8.3 and
     LFN files, rejecting duplicates, multi-cluster writes from empty files,
     and aligned/unaligned reads.
 12. fat32_delete() removes 8.3 and LFN files (marking 0xE5 and freeing FAT
     clusters), blocks deleting non-empty dirs or '.'/'..', and deletes empty
     directories cleanly.
"""

import shutil
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from common import (
    EXIT_PASS,
    REPO_ROOT,
    compile_nasm,
    get_toolchain,
    make_temp_dir,
    run_cmd,
    run_qemu,
)

TEST_C = r'''
#include <stdint.h>
#include <stdarg.h>
#include "test_io.h"
#include "kmodules/fs_driver.c"

extern uint8_t _test_end[];

/* -------------------------------------------------------------------------
 * Guard-page heap allocator with leak, overflow, and OOM-injection tracking
 * ------------------------------------------------------------------------- */
#define HEAP_PAGES 256u
#define MAX_ALLOCS 128u
#define GUARD_BYTE 0xA5u

static uint8_t heap_pool[HEAP_PAGES * PAGE_SIZE_BYTES] __attribute__((aligned(4096)));
static uint8_t page_state[HEAP_PAGES]; /* 0 = free, 1 = data, 2 = guard */

typedef struct {
    uint32_t start_page;
    uint32_t data_pages;
    uint8_t active;
} alloc_rec_t;

static alloc_rec_t alloc_recs[MAX_ALLOCS];
static uint32_t heap_live_pages = 0;
static uint32_t heap_live_allocs = 0;
static uint32_t heap_malloc_calls = 0;
static uint32_t heap_free_calls = 0;
static uint32_t heap_last_alloc_pages = 0;
static int32_t malloc_fail_after = -1; /* -1: disabled, 0: fail next, >0: countdown */

static void heap_verify_all_guards(void) {
    for (uint32_t i = 0; i < MAX_ALLOCS; i++) {
        if (!alloc_recs[i].active) {
            continue;
        }
        uint32_t guard_page = alloc_recs[i].start_page + alloc_recs[i].data_pages;
        uint8_t *g = heap_pool + guard_page * PAGE_SIZE_BYTES;
        for (uint32_t b = 0; b < PAGE_SIZE_BYTES; b++) {
            if (g[b] != GUARD_BYTE) {
                t_printf("Guard corruption: alloc=%u start=%u pages=%u byte=%u val=%x\n",
                         i, alloc_recs[i].start_page, alloc_recs[i].data_pages, b, g[b]);
                t_fail("heap buffer overflow detected in guard page");
            }
        }
    }
}

static void *heap_alloc_pages(uint32_t pages) {
    heap_malloc_calls++;
    heap_last_alloc_pages = pages;

    if (malloc_fail_after == 0) {
        malloc_fail_after = -1;
        return 0;
    }
    if (malloc_fail_after > 0) {
        malloc_fail_after--;
    }

    if (pages == 0) {
        t_fail("malloc called with 0 pages");
    }

    uint32_t need = pages + 1u; /* data pages + 1 trailing guard page */
    uint32_t run = 0;
    uint32_t start = HEAP_PAGES;
    for (uint32_t p = 0; p < HEAP_PAGES; p++) {
        if (page_state[p] == 0) {
            if (run == 0) {
                start = p;
            }
            run++;
            if (run == need) {
                break;
            }
        } else {
            run = 0;
            start = HEAP_PAGES;
        }
    }
    if (run < need) {
        t_fail("test heap exhausted");
    }

    int slot = -1;
    for (uint32_t i = 0; i < MAX_ALLOCS; i++) {
        if (!alloc_recs[i].active) {
            slot = (int)i;
            break;
        }
    }
    if (slot < 0) {
        t_fail("test alloc table full");
    }

    for (uint32_t p = 0; p < pages; p++) {
        page_state[start + p] = 1;
        uint8_t *dst = heap_pool + (start + p) * PAGE_SIZE_BYTES;
        for (uint32_t b = 0; b < PAGE_SIZE_BYTES; b++) {
            dst[b] = 0;
        }
    }
    page_state[start + pages] = 2;
    uint8_t *guard = heap_pool + (start + pages) * PAGE_SIZE_BYTES;
    for (uint32_t b = 0; b < PAGE_SIZE_BYTES; b++) {
        guard[b] = GUARD_BYTE;
    }

    alloc_recs[slot].start_page = start;
    alloc_recs[slot].data_pages = pages;
    alloc_recs[slot].active = 1;
    heap_live_pages += pages;
    heap_live_allocs++;

    return (void *)(heap_pool + start * PAGE_SIZE_BYTES);
}

static void heap_free_ptr(void *ptr) {
    if (!ptr) {
        t_fail("free called with NULL");
    }
    uintptr_t addr = (uintptr_t)ptr;
    uintptr_t base = (uintptr_t)heap_pool;
    if (addr < base || addr >= base + sizeof(heap_pool) || ((addr - base) & (PAGE_SIZE_BYTES - 1u)) != 0) {
        t_fail("free called with out-of-range or unaligned pointer");
    }
    uint32_t start = (uint32_t)((addr - base) / PAGE_SIZE_BYTES);

    int slot = -1;
    for (uint32_t i = 0; i < MAX_ALLOCS; i++) {
        if (alloc_recs[i].active && alloc_recs[i].start_page == start) {
            slot = (int)i;
            break;
        }
    }
    if (slot < 0) {
        t_fail("double-free or unknown pointer passed to free");
    }

    uint32_t pages = alloc_recs[slot].data_pages;
    uint8_t *guard = heap_pool + (start + pages) * PAGE_SIZE_BYTES;
    for (uint32_t b = 0; b < PAGE_SIZE_BYTES; b++) {
        if (guard[b] != GUARD_BYTE) {
            t_printf("Guard corruption on free: start=%u pages=%u byte=%u val=%x\n",
                     start, pages, b, guard[b]);
            t_fail("heap buffer overflow detected on free");
        }
    }

    for (uint32_t p = 0; p <= pages; p++) {
        page_state[start + p] = 0;
    }
    alloc_recs[slot].active = 0;
    heap_live_pages -= pages;
    heap_live_allocs--;
    heap_free_calls++;
}

/* -------------------------------------------------------------------------
 * In-memory block device + high-offset virtual capture mode + I/O telemetry
 * ------------------------------------------------------------------------- */
#define DISK_SIZE_BYTES (1024u * 1024u) /* 1 MiB = 2048 x 512B sectors */
#define SECTOR_SIZE 512u
#define RESERVED_SECTORS 32u
#define SECTORS_PER_FAT 128u /* 64 KiB = FAT_CACHE_SIZE_ENTRIES * 4 */
#define DATA_START_SECTOR (RESERVED_SECTORS + SECTORS_PER_FAT)

static uint8_t disk_buf[DISK_SIZE_BYTES] __attribute__((aligned(4096)));
static vfile_t disk_dev;

/* Virtual high-offset mode for >4 GiB cluster_offset_bytes verification. */
static uint8_t virtual_io_mode = 0;
static uint64_t virtual_expected_offset = 0;
static uint8_t virtual_cluster_buf[PAGE_SIZE_BYTES];

static uint32_t io_read_calls = 0;
static uint32_t io_write_calls = 0;
static uint64_t last_read_offset = 0;
static uint64_t last_read_count = 0;
static uint64_t last_write_offset = 0;
static uint64_t last_write_count = 0;

/* Track mountfiles returned by fake fcreate(). */
static vfile_t mount_vfiles[16];
static uint32_t mount_vfile_next = 0;

static void reset_io_telemetry(void) {
    io_read_calls = 0;
    io_write_calls = 0;
    last_read_offset = 0;
    last_read_count = 0;
    last_write_offset = 0;
    last_write_count = 0;
}

static uint32_t fake_api(unsigned int fn, ...) {
    va_list ap;
    va_start(ap, fn);
    uint32_t ret = 0;

    switch (fn) {
        case MODULE_API_REGISTER:
        case MODULE_MESSAGE_HANDLER:
            ret = 0;
            break;
        case MODULE_API_PRINT: {
            const char *mod = va_arg(ap, const char *);
            const char *fmt = va_arg(ap, const char *);
            t_puts("[");
            t_puts(mod ? mod : "?");
            t_puts("] ");
            t_vprintf(fmt, ap);
            break;
        }
        case MODULE_API_MALLOC: {
            uint32_t pages = va_arg(ap, uint32_t);
            ret = (uint32_t)heap_alloc_pages(pages);
            break;
        }
        case MODULE_API_FREE: {
            void *ptr = va_arg(ap, void *);
            heap_free_ptr(ptr);
            break;
        }
        case MODULE_API_CREAT: {
            const char *name = va_arg(ap, const char *);
            uint32_t flags = va_arg(ap, uint32_t);
            T_ASSERT(mount_vfile_next < 16u, "mount_vfiles pool exhausted");
            vfile_t *vf = &mount_vfiles[mount_vfile_next++];
            memclr((char *)vf, sizeof(vfile_t));
            if (name) {
                uint32_t nlen = strlen((char *)name);
                if (nlen >= sizeof(vf->name)) {
                    nlen = sizeof(vf->name) - 1u;
                }
                memcpy((char *)name, vf->name, nlen);
                vf->name[nlen] = 0;
            }
            vf->flags = (uint16_t)flags;
            ret = (uint32_t)vf;
            break;
        }
        case MODULE_API_READ: {
            vfile_t *file = va_arg(ap, vfile_t *);
            char *buf = va_arg(ap, char *);
            uint64_t offset = va_arg(ap, uint64_t);
            uint64_t count = va_arg(ap, uint64_t);
            T_ASSERT(file == &disk_dev, "unexpected read target");
            io_read_calls++;
            last_read_offset = offset;
            last_read_count = count;
            if (virtual_io_mode) {
                T_ASSERT(offset == virtual_expected_offset, "virtual read offset mismatch (32-bit overflow?)");
                T_ASSERT(count <= sizeof(virtual_cluster_buf), "virtual read count too large");
                memcpy((char *)virtual_cluster_buf, buf, (uint32_t)count);
                ret = (uint32_t)count;
            } else {
                T_ASSERT(offset <= DISK_SIZE_BYTES && count <= DISK_SIZE_BYTES - offset,
                         "disk read out of bounds");
                memcpy((char *)(disk_buf + (uint32_t)offset), buf, (uint32_t)count);
                ret = (uint32_t)count;
            }
            break;
        }
        case MODULE_API_WRITE: {
            vfile_t *file = va_arg(ap, vfile_t *);
            char *buf = va_arg(ap, char *);
            uint64_t offset = va_arg(ap, uint64_t);
            uint64_t count = va_arg(ap, uint64_t);
            T_ASSERT(file == &disk_dev, "unexpected write target");
            io_write_calls++;
            last_write_offset = offset;
            last_write_count = count;
            if (virtual_io_mode) {
                T_ASSERT(offset == virtual_expected_offset, "virtual write offset mismatch (32-bit overflow?)");
                T_ASSERT(count <= sizeof(virtual_cluster_buf), "virtual write count too large");
                memcpy(buf, (char *)virtual_cluster_buf, (uint32_t)count);
                ret = (uint32_t)count;
            } else {
                T_ASSERT(offset <= DISK_SIZE_BYTES && count <= DISK_SIZE_BYTES - offset,
                         "disk write out of bounds");
                memcpy(buf, (char *)(disk_buf + (uint32_t)offset), (uint32_t)count);
                ret = (uint32_t)count;
            }
            break;
        }
        case MODULE_API_IS_INTERRUPT:
            ret = 0;
            break;
        case MODULE_API_GET_CPID:
            ret = 1;
            break;
        case MODULE_API_BLOCK_PID:
        case MODULE_API_UNBLOCK_PID:
            ret = 0;
            break;
        default:
            t_printf("Unexpected module API call: %u\n", fn);
            t_fail("unexpected module API call in FAT32 test");
    }

    va_end(ap);
    return ret;
}

/* -------------------------------------------------------------------------
 * FAT32 disk image formatting and on-disk helper utilities
 * ------------------------------------------------------------------------- */
static uint32_t g_spc = 0;

static uint32_t cluster_bytes(void) {
    return SECTOR_SIZE * g_spc;
}

static uint32_t cluster_disk_offset(uint32_t cluster) {
    return DATA_START_SECTOR * SECTOR_SIZE + (cluster - 2u) * cluster_bytes();
}

static uint32_t *disk_fat_table(void) {
    return (uint32_t *)(disk_buf + RESERVED_SECTORS * SECTOR_SIZE);
}

static fat_dirent_t *disk_cluster_dirents(uint32_t cluster) {
    return (fat_dirent_t *)(disk_buf + cluster_disk_offset(cluster));
}

static void format_fat32_disk(uint8_t sectors_per_cluster) {
    g_spc = sectors_per_cluster;
    memclr((char *)disk_buf, sizeof(disk_buf));

    fat32_bpb_t *bpb = (fat32_bpb_t *)disk_buf;
    bpb->bytes_per_sector = SECTOR_SIZE;
    bpb->sectors_per_cluster = sectors_per_cluster;
    bpb->reserved_sectors = RESERVED_SECTORS;
    bpb->fat_count = 1;
    bpb->root_dir_entries = 0;
    bpb->sectors_small = 0;
    bpb->media = 0xF8;
    bpb->sectors_per_fat_16 = 0;
    bpb->sector_count = DISK_SIZE_BYTES / SECTOR_SIZE;
    bpb->sectors_per_fat = SECTORS_PER_FAT;
    bpb->root_dir_cluster = 2;
    bpb->fsinfo_sector = 1;
    bpb->signature = 0x29;
    bpb->bootable_sig = 0xAA55;

    fsinfo_t *fsi = (fsinfo_t *)(disk_buf + SECTOR_SIZE);
    fsi->lead_sig = FAT32_FSINFO_LEAD_SIG;
    fsi->sig2 = FAT32_FSINFO_SIG2;
    fsi->first_free_cluster = 2;
    fsi->last_free_cluster_count = 0xFFFFFFFFu;
    fsi->trail_sig = FAT32_FSINFO_TRAIL_SIG;

    uint32_t *fat = disk_fat_table();
    fat[0] = 0x0FFFFFF8u;
    fat[1] = FAT32_EOC;
    fat[2] = FAT32_EOC; /* Root directory initial cluster */

    memclr((char *)&disk_dev, sizeof(disk_dev));
    disk_dev.block_size_bytes = SECTOR_SIZE;
    disk_dev.size = DISK_SIZE_BYTES;
}

static vfile_t *mount_formatted_disk(const char *path) {
    uint32_t before = mount_vfile_next;
    uint32_t rc = fat32_mount(&disk_dev, (char *)path, 0);
    T_ASSERT(rc == 0, "fat32_mount failed on valid FAT32 volume");
    T_ASSERT(mount_vfile_next == before + 1u, "expected 1 mountfile created");
    return &mount_vfiles[before];
}

static void write_sfn_dirent(fat_dirent_t *slot, const char name11[11], uint8_t flags,
                             uint32_t first_cluster, uint32_t size) {
    memclr((char *)slot, sizeof(fat_dirent_t));
    memcpy((char *)name11, slot->name, 11);
    slot->flags = flags;
    slot->cluster_high = (uint16_t)(first_cluster >> 16);
    slot->cluster_low = (uint16_t)(first_cluster & 0xFFFFu);
    slot->size = size;
}

/* Populate an LFN entry sequence followed by its 8.3 short dirent at start_idx. */
static uint32_t write_lfn_and_sfn(fat_dirent_t *dir, uint32_t start_idx, const char *long_name,
                                  const char sfn11[11], uint8_t flags,
                                  uint32_t first_cluster, uint32_t size) {
    uint32_t len = strlen((char *)long_name);
    uint32_t lfn_count = (len + 12u) / 13u;
    uint8_t cksum = lfn_checksum((const uint8_t *)sfn11);

    for (uint32_t seq = lfn_count; seq >= 1u; seq--) {
        uint32_t slot_idx = start_idx + (lfn_count - seq);
        fat_lfn_t *lfn = (fat_lfn_t *)&dir[slot_idx];
        memclr((char *)lfn, sizeof(fat_lfn_t));
        lfn->entry_no = (uint8_t)(seq | (seq == lfn_count ? 0x40u : 0u));
        lfn->attribute = FAT32_LONG_FILE_NAME;
        lfn->checksum = cksum;

        uint32_t base = (seq - 1u) * 13u;
        for (uint32_t k = 0; k < 13u; k++) {
            uint16_t ch;
            if (base + k < len) {
                ch = (uint8_t)long_name[base + k];
            } else if (base + k == len) {
                ch = 0x0000u;
            } else {
                ch = 0xFFFFu;
            }
            if (k < 5u) {
                lfn->name0[k] = ch;
            } else if (k < 11u) {
                lfn->name1[k - 5u] = ch;
            } else {
                lfn->name2[k - 11u] = ch;
            }
        }
    }

    write_sfn_dirent(&dir[start_idx + lfn_count], sfn11, flags, first_cluster, size);
    return start_idx + lfn_count + 1u;
}

static uint8_t io_buf[24576];
static uint8_t read_buf[24576];

/* -------------------------------------------------------------------------
 * Test 1: Issue #128 - >4 KiB clusters (8 KiB) with dirent_offset >= 128
 * ------------------------------------------------------------------------- */
static void test_writeback_large_cluster(void) {
    t_puts("  [1] dirent_writeback with 8 KiB cluster and dirent_offset=200 (>=128)\n");
    format_fat32_disk(16); /* 16 * 512 = 8192 B (2 pages, 256 dirents/cluster) */

    uint32_t *fat = disk_fat_table();
    fat[3] = FAT32_EOC; /* Initial data cluster for target file */

    fat_dirent_t *root = disk_cluster_dirents(2);
    /* Mark entries 0..198 as deleted (0xE5) so scan reaches index 200. */
    for (uint32_t i = 0; i < 199u; i++) {
        root[i].name[0] = (char)0xE5;
    }
    write_sfn_dirent(&root[199], "BEFORE  TXT", FAT32_ARCHIVE, 4, 111);
    write_sfn_dirent(&root[200], "BIGCLUSTTXT", FAT32_ARCHIVE, 3, 10);
    write_sfn_dirent(&root[201], "AFTER   TXT", FAT32_ARCHIVE, 5, 222);

    vfile_t *mnt = mount_formatted_disk("/mnt8k");
    vfile_t *f = fat32_open("BIGCLUST.TXT", mnt);
    T_ASSERT(f != 0, "failed to open BIGCLUST.TXT at dirent index 200");
    fat_open_file_t *of = (fat_open_file_t *)f->private;
    T_ASSERT(of->dirent_offset == 200u, "expected dirent_offset == 200");

    /* Direct dirent_writeback check: verify exact 2-page alloc, 8192B I/O, 0 leak, return 0. */
    of->size_bytes = 4321u;
    uint32_t live_before = heap_live_pages;
    uint32_t free_before = heap_free_calls;
    reset_io_telemetry();

    int wb_rc = dirent_writeback(f);
    T_ASSERT(wb_rc == 0, "dirent_writeback must return 0 on success");
    T_ASSERT(heap_last_alloc_pages == 2u, "8 KiB cluster must allocate 2 pages");
    T_ASSERT(heap_live_pages == live_before, "dirent_writeback leaked pages (8 KiB)");
    T_ASSERT(heap_free_calls == free_before + 1u, "dirent_writeback must free its buffer");
    T_ASSERT(io_read_calls == 1u && last_read_count == 8192u, "must read exact 8192 bytes");
    T_ASSERT(io_write_calls == 1u && last_write_count == 8192u, "must write exact 8192 bytes");
    T_ASSERT(last_read_offset == cluster_disk_offset(2) && last_write_offset == cluster_disk_offset(2),
             "wrong dirent cluster offset for 8 KiB cluster");
    T_ASSERT(root[200].size == 4321u, "root[200].size not persisted");
    T_ASSERT(root[199].size == 111u && root[201].size == 222u, "neighboring dirents corrupted");
    heap_verify_all_guards();

    /* Also exercise through fat32_write() across 2 x 8 KiB clusters (10000 bytes). */
    for (uint32_t i = 0; i < 10000u; i++) {
        io_buf[i] = (uint8_t)((i * 37u + 13u) & 0xFFu);
    }
    live_before = heap_live_pages;
    int wr_rc = fat32_write(f, io_buf, 0, 10000u);
    T_ASSERT(wr_rc == 10000, "fat32_write failed on 8 KiB cluster");
    T_ASSERT(heap_live_pages == live_before, "fat32_write leaked pages on 8 KiB cluster");
    T_ASSERT(root[200].size == 10000u, "fat32_write did not persist size=10000 at index 200");
    T_ASSERT(root[199].size == 111u && root[201].size == 222u, "neighbors corrupted after fat32_write");

    vfile_t *f2 = fat32_open("BIGCLUST.TXT", mnt);
    T_ASSERT(f2 != 0 && f2->size == 10000u, "re-opened file size mismatch");
    memclr((char *)read_buf, 10000u);
    T_ASSERT(fat32_read(f2, read_buf, 0, 10000u) == 10000, "fat32_read failed");
    for (uint32_t i = 0; i < 10000u; i++) {
        T_ASSERT(read_buf[i] == io_buf[i], "8 KiB write/read data mismatch");
    }

    T_ASSERT(fat32_unmount(mnt) == 0, "unmount /mnt8k failed");
    heap_verify_all_guards();
}

/* -------------------------------------------------------------------------
 * Test 2: Issue #128 - <4 KiB clusters (512 B and 2048 B) never touch 4 KiB
 * ------------------------------------------------------------------------- */
static void test_writeback_small_cluster(uint8_t spc, const char *mount_path) {
    uint32_t csz = (uint32_t)spc * SECTOR_SIZE;
    t_printf("  [2] dirent_writeback with %u B cluster (<4 KiB)\n", csz);
    format_fat32_disk(spc);

    uint32_t *fat = disk_fat_table();
    fat[3] = FAT32_EOC; /* Adjacent sentinel cluster */
    fat[4] = FAT32_EOC; /* File data cluster */

    /* Fill cluster 3 (immediately after root cluster 2) with sentinel bytes. */
    uint8_t *adj = disk_buf + cluster_disk_offset(3);
    for (uint32_t i = 0; i < csz; i++) {
        adj[i] = 0xC3u;
    }

    fat_dirent_t *root = disk_cluster_dirents(2);
    write_sfn_dirent(&root[0], "SMALL   TXT", FAT32_ARCHIVE, 4, 0);

    vfile_t *mnt = mount_formatted_disk(mount_path);
    vfile_t *f = fat32_open("SMALL.TXT", mnt);
    T_ASSERT(f != 0, "failed to open SMALL.TXT");

    fat_open_file_t *of = (fat_open_file_t *)f->private;
    of->size_bytes = 777u;

    uint32_t live_before = heap_live_pages;
    reset_io_telemetry();
    int wb_rc = dirent_writeback(f);
    T_ASSERT(wb_rc == 0, "dirent_writeback failed on sub-4KiB cluster");
    T_ASSERT(heap_last_alloc_pages == 1u, "sub-4KiB cluster must allocate 1 page");
    T_ASSERT(heap_live_pages == live_before, "sub-4KiB dirent_writeback leaked memory");
    T_ASSERT(io_read_calls == 1u && last_read_count == csz, "read count must equal cluster_size_bytes");
    T_ASSERT(io_write_calls == 1u && last_write_count == csz, "write count must equal cluster_size_bytes");
    T_ASSERT(root[0].size == 777u, "small cluster dirent size not updated");

    /* Adjacent cluster 3 must be completely untouched. */
    for (uint32_t i = 0; i < csz; i++) {
        T_ASSERT(adj[i] == 0xC3u, "adjacent cluster overwritten by small-cluster writeback");
    }

    T_ASSERT(fat32_unmount(mnt) == 0, "unmount small cluster volume failed");
    heap_verify_all_guards();
}

/* -------------------------------------------------------------------------
 * Test 3: Multi-cluster directory dirent_writeback (chain walk)
 * ------------------------------------------------------------------------- */
static void test_writeback_multicluster_dir(void) {
    t_puts("  [3] dirent_writeback in multi-cluster directory (512 B clusters)\n");
    format_fat32_disk(1); /* 512 B = 16 dirents/cluster */

    uint32_t *fat = disk_fat_table();
    fat[2] = 5;           /* Root cluster 2 -> cluster 5 */
    fat[5] = FAT32_EOC;
    fat[6] = FAT32_EOC;   /* File data cluster */

    fat_dirent_t *c2 = disk_cluster_dirents(2);
    fat_dirent_t *c5 = disk_cluster_dirents(5);
    for (uint32_t i = 0; i < 16u; i++) {
        c2[i].name[0] = (char)0xE5;
    }
    for (uint32_t i = 0; i < 4u; i++) {
        c5[i].name[0] = (char)0xE5;
    }
    write_sfn_dirent(&c5[4], "SECOND  DAT", FAT32_ARCHIVE, 6, 55);

    vfile_t *mnt = mount_formatted_disk("/mntmc");
    vfile_t *f = fat32_open("SECOND.DAT", mnt);
    T_ASSERT(f != 0, "failed to open SECOND.DAT in 2nd directory cluster");
    fat_open_file_t *of = (fat_open_file_t *)f->private;
    T_ASSERT(of->dirent_offset == 20u, "expected dirent_offset == 20 (16 + 4)");

    of->size_bytes = 999u;
    uint32_t live_before = heap_live_pages;
    reset_io_telemetry();
    int rc = dirent_writeback(f);
    T_ASSERT(rc == 0, "multi-cluster dir writeback failed");
    T_ASSERT(heap_live_pages == live_before, "multi-cluster dir writeback leaked");
    T_ASSERT(last_read_offset == cluster_disk_offset(5) && last_read_count == 512u,
             "multi-cluster dir read wrong cluster or size");
    T_ASSERT(last_write_offset == cluster_disk_offset(5) && last_write_count == 512u,
             "multi-cluster dir wrote wrong cluster or size");
    T_ASSERT(c5[4].size == 999u, "dirent in 2nd dir cluster not updated");
    T_ASSERT((uint8_t)c2[4].name[0] == 0xE5u, "1st dir cluster was unexpectedly modified");

    T_ASSERT(fat32_unmount(mnt) == 0, "unmount /mntmc failed");
    heap_verify_all_guards();
}

/* -------------------------------------------------------------------------
 * Test 4: Cluster chain validation, root-dir no-op, OOM, and fat32_write err
 * ------------------------------------------------------------------------- */
static void test_writeback_errors_and_oom(void) {
    t_puts("  [4] dirent_writeback chain validation, root no-op, OOM, fat32_write error propagation\n");
    format_fat32_disk(8); /* 4096 B clusters, 128 dirents/cluster */

    uint32_t *fat = disk_fat_table();
    fat[2] = 0x0FFFFFF8u; /* FAT32_EOC_MIN (< FAT32_EOC) to test EOC threshold */
    fat[3] = FAT32_EOC;   /* File data cluster */
    fat[5] = 0x0FFFFFF8u; /* Intermediate EOC for 2-step chain */
    fat[7] = 0;           /* Free cluster in chain */
    fat[8] = 1;           /* Reserved cluster 1 in chain */

    fat_dirent_t *root = disk_cluster_dirents(2);
    write_sfn_dirent(&root[0], "ERRTEST TXT", FAT32_ARCHIVE, 3, 16);

    vfile_t *mnt = mount_formatted_disk("/mnterr");
    vfile_t *f = fat32_open("ERRTEST.TXT", mnt);
    T_ASSERT(f != 0, "failed to open ERRTEST.TXT");
    fat_open_file_t *of = (fat_open_file_t *)f->private;

    /* NULL checks */
    T_ASSERT(dirent_writeback(0) == -1, "NULL file must return -1");
    vfile_t empty_vf;
    memclr((char *)&empty_vf, sizeof(empty_vf));
    T_ASSERT(dirent_writeback(&empty_vf) == -1, "NULL private must return -1");

    /* Root directory sentinel (dirent_cluster == 0): must be no-op returning 0. */
    uint32_t saved_dc = of->dirent_cluster;
    uint32_t saved_do = of->dirent_offset;
    of->dirent_cluster = 0;
    of->dirent_offset = 0;
    uint32_t mallocs_before = heap_malloc_calls;
    reset_io_telemetry();
    T_ASSERT(dirent_writeback(f) == 0, "root dir (dirent_cluster==0) must return 0");
    T_ASSERT(io_read_calls == 0 && io_write_calls == 0 && heap_malloc_calls == mallocs_before,
             "root dir writeback must perform no I/O or malloc");

    /* Invalid starting dirent_cluster: 1 and FAT32_EOC_MIN */
    of->dirent_cluster = 1;
    reset_io_telemetry();
    T_ASSERT(dirent_writeback(f) == -1, "dirent_cluster==1 must return -1");
    T_ASSERT(io_read_calls == 0 && io_write_calls == 0, "invalid start cluster must not do I/O");

    of->dirent_cluster = 0x0FFFFFF8u;
    reset_io_telemetry();
    T_ASSERT(dirent_writeback(f) == -1, "dirent_cluster==FAT32_EOC_MIN must return -1");
    T_ASSERT(io_read_calls == 0 && io_write_calls == 0, "EOC start cluster must not do I/O");

    /* 1-step chain hitting FAT32_EOC_MIN (0x0FFFFFF8) on the final step. */
    of->dirent_cluster = 2;
    of->dirent_offset = 128u; /* step 1: fat[2] == 0x0FFFFFF8 */
    reset_io_telemetry();
    T_ASSERT(dirent_writeback(f) == -1, "1-step chain ending at FAT32_EOC_MIN must return -1");
    T_ASSERT(io_write_calls == 0, "truncated chain must not write to disk");

    /* Multi-step chain hitting FAT32_EOC_MIN at intermediate step. */
    fat32_set_next_cluster(4, 5, of->mount_index);
    fat32_set_next_cluster(5, 0x0FFFFFF8u, of->mount_index);
    of->dirent_cluster = 4;
    of->dirent_offset = 384u; /* step 3: 4 -> 5 -> 0x0FFFFFF8 */
    reset_io_telemetry();
    T_ASSERT(dirent_writeback(f) == -1, "multi-step chain hitting FAT32_EOC_MIN must return -1");
    T_ASSERT(io_write_calls == 0, "intermediate EOC must not write");

    /* Chain hitting cluster 0 or cluster 1 */
    of->dirent_cluster = 7; /* fat[7] == 0 */
    of->dirent_offset = 128u;
    T_ASSERT(dirent_writeback(f) == -1, "chain hitting cluster 0 must return -1");
    of->dirent_cluster = 8; /* fat[8] == 1 */
    of->dirent_offset = 128u;
    T_ASSERT(dirent_writeback(f) == -1, "chain hitting cluster 1 must return -1");

    /* Restore valid dirent location and test malloc() == NULL. */
    of->dirent_cluster = saved_dc;
    of->dirent_offset = saved_do;
    uint32_t live_before = heap_live_pages;
    uint32_t frees_before = heap_free_calls;
    reset_io_telemetry();
    malloc_fail_after = 0;
    T_ASSERT(dirent_writeback(f) == -1, "malloc NULL in dirent_writeback must return -1");
    T_ASSERT(io_read_calls == 0 && io_write_calls == 0, "OOM writeback must do zero I/O");
    T_ASSERT(heap_live_pages == live_before && heap_free_calls == frees_before,
             "OOM writeback must neither leak nor free NULL");

    /* Test fat32_write() checking and propagating dirent_writeback() failure. */
    uint8_t payload[64];
    for (uint32_t i = 0; i < sizeof(payload); i++) {
        payload[i] = (uint8_t)i;
    }
    /* File already has cluster 3 allocated and cached, so the only malloc in fat32_write is dirent_writeback. */
    malloc_fail_after = 0;
    int wr_rc = fat32_write(f, payload, 0, sizeof(payload));
    T_ASSERT(wr_rc == -1, "fat32_write must return -1 when dirent_writeback fails");
    T_ASSERT(heap_live_pages == live_before, "fat32_write OOM path leaked pages");

    /* Repeated successful calls (64 writebacks + 32 fat32_writes): zero leak. */
    for (uint32_t i = 0; i < 64u; i++) {
        of->size_bytes = 100u + i;
        T_ASSERT(dirent_writeback(f) == 0, "repeated dirent_writeback failed");
    }
    for (uint32_t i = 0; i < 32u; i++) {
        T_ASSERT(fat32_write(f, payload, 0, sizeof(payload)) == (int)sizeof(payload),
                 "repeated fat32_write failed");
    }
    T_ASSERT(heap_live_pages == live_before, "repeated writeback/fat32_write leaked pages");
    T_ASSERT(root[0].size == 163u, "final dirent size mismatch after repeated calls");

    /* Standard 4 KiB exact count check. */
    reset_io_telemetry();
    T_ASSERT(dirent_writeback(f) == 0, "4 KiB dirent_writeback failed");
    T_ASSERT(last_read_count == 4096u && last_write_count == 4096u, "4 KiB cluster count mismatch");

    T_ASSERT(fat32_unmount(mnt) == 0, "unmount /mnterr failed");
    heap_verify_all_guards();
}

/* -------------------------------------------------------------------------
 * Test 5: 64-bit cluster_offset_bytes arithmetic (> 4 GiB offset)
 * ------------------------------------------------------------------------- */
static void test_writeback_64bit_offset(void) {
    t_puts("  [5] dirent_writeback 64-bit cluster_offset_bytes (>4 GiB)\n");
    format_fat32_disk(8); /* 4096 B clusters */
    vfile_t *mnt = mount_formatted_disk("/mnt64");

    /* Craft a vfile whose dirent_cluster = 0x100002 -> (cluster-2)*4096 = 0x100000000ULL (4 GiB). */
    fat_open_file_t synthetic_of;
    memclr((char *)&synthetic_of, sizeof(synthetic_of));
    synthetic_of.mount_index = mnt->id;
    synthetic_of.dirent_cluster = 0x00100002u;
    synthetic_of.dirent_offset = 5u;
    synthetic_of.first_cluster = 0x00010009u;
    synthetic_of.size_bytes = 0x12345678u;
    synthetic_of.file_flags = FAT32_ARCHIVE;

    vfile_t synthetic_vf;
    memclr((char *)&synthetic_vf, sizeof(synthetic_vf));
    synthetic_vf.private = &synthetic_of;

    memclr((char *)virtual_cluster_buf, sizeof(virtual_cluster_buf));
    fat_dirent_t *vdir = (fat_dirent_t *)virtual_cluster_buf;
    write_sfn_dirent(&vdir[5], "HUGE64  BIN", FAT32_ARCHIVE, 0, 0);

    virtual_expected_offset = ((uint64_t)(0x00100002u - 2u) * 4096ULL) +
                              ((uint64_t)DATA_START_SECTOR * SECTOR_SIZE);
    T_ASSERT((virtual_expected_offset >> 32) == 1ULL, "expected offset must exceed 4 GiB");

    virtual_io_mode = 1;
    reset_io_telemetry();
    uint32_t live_before = heap_live_pages;
    int rc = dirent_writeback(&synthetic_vf);
    virtual_io_mode = 0;

    T_ASSERT(rc == 0, "64-bit offset dirent_writeback failed");
    T_ASSERT(heap_live_pages == live_before, "64-bit offset dirent_writeback leaked");
    T_ASSERT(io_read_calls == 1u && io_write_calls == 1u, "expected 1 read and 1 write");
    T_ASSERT(last_read_offset == virtual_expected_offset, "64-bit read offset truncated");
    T_ASSERT(last_write_offset == virtual_expected_offset, "64-bit write offset truncated");
    T_ASSERT(vdir[5].size == 0x12345678u, "64-bit target dirent size mismatch");
    T_ASSERT(vdir[5].cluster_high == 0x0001u && vdir[5].cluster_low == 0x0009u,
             "64-bit target dirent cluster mismatch");

    T_ASSERT(fat32_unmount(mnt) == 0, "unmount /mnt64 failed");
    heap_verify_all_guards();
}

/* -------------------------------------------------------------------------
 * Test 6: General FAT32 behavior - mount validation, open, stat, readdir,
 *         create (8.3 + LFN), write, read, delete, and unmount
 * ------------------------------------------------------------------------- */
static void test_general_fat32_behavior(void) {
    t_puts("  [6] General FAT32 behavior: mount BPB checks, open, stat, readdir, create, R/W, delete, unmount\n");

    /* 6a. Invalid BPB rejection must fail cleanly with zero leaked pages. */
    format_fat32_disk(8);
    fat32_bpb_t *bpb = (fat32_bpb_t *)disk_buf;
    uint32_t live_before = heap_live_pages;

    bpb->bootable_sig = 0x1234;
    T_ASSERT(fat32_mount(&disk_dev, "/bad1", 0) == (uint32_t)-1, "bad boot sig accepted");
    bpb->bootable_sig = 0xAA55;

    bpb->sectors_per_cluster = 3; /* not power of 2 */
    T_ASSERT(fat32_mount(&disk_dev, "/bad2", 0) == (uint32_t)-1, "non-pow2 spc accepted");
    bpb->sectors_per_cluster = 8;

    bpb->sectors_small = 100; /* FAT12/16 indicator */
    T_ASSERT(fat32_mount(&disk_dev, "/bad3", 0) == (uint32_t)-1, "FAT16 sectors_small accepted");
    bpb->sectors_small = 0;

    bpb->bytes_per_sector = 256; /* < 512 */
    T_ASSERT(fat32_mount(&disk_dev, "/bad4", 0) == (uint32_t)-1, "bytes_per_sector<512 accepted");
    bpb->bytes_per_sector = 512;

    bpb->sector_count = RESERVED_SECTORS + SECTORS_PER_FAT; /* too small for 1 cluster */
    T_ASSERT(fat32_mount(&disk_dev, "/bad5", 0) == (uint32_t)-1, "tiny sector_count accepted");
    T_ASSERT(heap_live_pages == live_before, "rejected fat32_mount calls leaked BPB memory");

    /* 6b. Populate a realistic FAT32 tree with 4 KiB clusters. */
    format_fat32_disk(8); /* 4096 B clusters */
    uint32_t *fat = disk_fat_table();
    fat[3] = FAT32_EOC; /* README.TXT */
    fat[4] = FAT32_EOC; /* SUBDIR */
    fat[5] = FAT32_EOC; /* long_filename_example_file.txt */
    fat[6] = FAT32_EOC; /* SUBDIR/NESTED.TXT */

    const char *readme_text = "Hello KimisOS FAT32!";
    uint32_t readme_len = strlen((char *)readme_text);
    memcpy((char *)readme_text, (char *)(disk_buf + cluster_disk_offset(3)), readme_len);

    const char *lfn_text = "Long filename payload verified.";
    uint32_t lfn_len = strlen((char *)lfn_text);
    memcpy((char *)lfn_text, (char *)(disk_buf + cluster_disk_offset(5)), lfn_len);

    const char *nested_text = "Inside SUBDIR!";
    uint32_t nested_len = strlen((char *)nested_text);
    memcpy((char *)nested_text, (char *)(disk_buf + cluster_disk_offset(6)), nested_len);

    fat_dirent_t *root = disk_cluster_dirents(2);
    uint32_t idx = 0;
    write_sfn_dirent(&root[idx++], "KIMISOS    ", FAT32_VOLUME_ID, 0, 0);
    write_sfn_dirent(&root[idx++], "DELETED TXT", FAT32_ARCHIVE, 0, 12);
    root[idx - 1].name[0] = (char)0xE5;
    write_sfn_dirent(&root[idx++], "README  TXT", FAT32_ARCHIVE, 3, readme_len);
    write_sfn_dirent(&root[idx++], "SUBDIR     ", FAT32_DIRECTORY, 4, 0);
    idx = write_lfn_and_sfn(root, idx, "long_filename_example_file.txt",
                            "LONGFI~1TXT", FAT32_ARCHIVE, 5, lfn_len);

    fat_dirent_t *sub = disk_cluster_dirents(4);
    write_sfn_dirent(&sub[0], ".          ", FAT32_DIRECTORY, 4, 0);
    write_sfn_dirent(&sub[1], "..         ", FAT32_DIRECTORY, 2, 0);
    write_sfn_dirent(&sub[2], "NESTED  TXT", FAT32_ARCHIVE, 6, nested_len);

    vfile_t *mnt = mount_formatted_disk("/sys");
    T_ASSERT(mnt->fileops == &fat32_fileops, "mountfile fileops not set");
    T_ASSERT(mnt->block_size_bytes == 4096u, "mountfile block_size_bytes mismatch");

    /* 6c. Open + stat + read on 8.3, LFN, nested, and missing files. */
    T_ASSERT(fat32_open("DOES_NOT_EXIST.TXT", mnt) == 0, "missing file must return NULL");

    vfile_t *f_readme = fat32_open("README.TXT", mnt);
    T_ASSERT(f_readme != 0, "open README.TXT failed");
    dirent_t st;
    T_ASSERT(fat32_stat(f_readme, &st) == 0, "stat README.TXT failed");
    T_ASSERT(st.size == readme_len && !strcmp(st.name, "README.TXT"), "README.TXT stat mismatch");
    memclr((char *)read_buf, 64);
    T_ASSERT(fat32_read(f_readme, read_buf, 0, readme_len) == (int)readme_len, "read README.TXT failed");
    T_ASSERT(!strcmp((char *)read_buf, (char *)readme_text), "README.TXT contents mismatch");

    /* Unaligned slice read */
    memclr((char *)read_buf, 64);
    T_ASSERT(fat32_read(f_readme, read_buf, 6, 7) == 7, "unaligned read failed");
    T_ASSERT(!strcmp((char *)read_buf, "KimisOS"), "unaligned slice mismatch");

    vfile_t *f_lfn = fat32_open("long_filename_example_file.txt", mnt);
    T_ASSERT(f_lfn != 0 && f_lfn->size == lfn_len, "open LFN file failed");
    memclr((char *)read_buf, 64);
    T_ASSERT(fat32_read(f_lfn, read_buf, 0, lfn_len) == (int)lfn_len, "read LFN file failed");
    T_ASSERT(!strcmp((char *)read_buf, (char *)lfn_text), "LFN file contents mismatch");

    vfile_t *f_nested = fat32_open("SUBDIR/NESTED.TXT", mnt);
    T_ASSERT(f_nested != 0 && f_nested->size == nested_len, "open SUBDIR/NESTED.TXT failed");
    memclr((char *)read_buf, 64);
    T_ASSERT(fat32_read(f_nested, read_buf, 0, nested_len) == (int)nested_len, "read nested failed");
    T_ASSERT(!strcmp((char *)read_buf, (char *)nested_text), "nested contents mismatch");

    /* 6d. fat32_readdir skips volume ID and 0xE5, decodes 8.3 and LFN, and paginates. */
    T_ASSERT(fat32_readdir(f_readme, &st, 0, 1) == -1, "readdir on regular file must fail");
    dirent_t entries[8];
    int n_ent = fat32_readdir(mnt, entries, 0, 8);
    T_ASSERT(n_ent == 3, "root readdir should return exactly 3 entries");
    T_ASSERT(!strcmp(entries[0].name, "README.TXT"), "readdir[0] mismatch");
    T_ASSERT(!strcmp(entries[1].name, "SUBDIR") && (entries[1].flags & FS_FILE_IS_DIR), "readdir[1] mismatch");
    T_ASSERT(!strcmp(entries[2].name, "long_filename_example_file.txt"), "readdir[2] LFN mismatch");

    dirent_t page_ent[2];
    T_ASSERT(fat32_readdir(mnt, page_ent, 1, 2) == 2, "readdir pagination count mismatch");
    T_ASSERT(!strcmp(page_ent[0].name, "SUBDIR") &&
             !strcmp(page_ent[1].name, "long_filename_example_file.txt"),
             "readdir pagination entries mismatch");

    /* 6e. fat32_create (8.3 + LFN) via mount-relative paths and opened root handle. */
    vfile_t *subdir = fat32_open("SUBDIR", mnt);
    T_ASSERT(subdir != 0, "open SUBDIR failed");

    vfile_t *created_sfn = fat32_create(mnt, "SUBDIR/NEW83.TXT", FS_FILE_ARCHIVE);
    T_ASSERT(created_sfn != 0, "fat32_create SUBDIR/NEW83.TXT failed");
    T_ASSERT(fat32_create(mnt, "SUBDIR/NEW83.TXT", FS_FILE_ARCHIVE) == 0,
             "duplicate fat32_create must be rejected");

    vfile_t *created_lfn = fat32_create(mnt, "SUBDIR/created_multi_cluster_lfn_file.txt", FS_FILE_ARCHIVE);
    T_ASSERT(created_lfn != 0, "fat32_create SUBDIR LFN failed");

    /* Also create in root using opened root handle (exercises dirent_cluster==0 no-op safely). */
    vfile_t *root_handle = fat32_open("", mnt);
    T_ASSERT(root_handle != 0, "open root handle failed");
    vfile_t *root_new = fat32_create(root_handle, "ROOTNEW.TXT", FS_FILE_ARCHIVE);
    T_ASSERT(root_new != 0, "fat32_create in root via opened handle failed");

    /* Write multi-cluster data (10000 B = 2.44 x 4 KiB clusters) to newly created empty file. */
    for (uint32_t i = 0; i < 10000u; i++) {
        io_buf[i] = (uint8_t)((i * 19u + 7u) & 0xFFu);
    }
    live_before = heap_live_pages;
    T_ASSERT(fat32_write(created_lfn, io_buf, 0, 10000u) == 10000,
             "multi-cluster fat32_write to created file failed");
    T_ASSERT(heap_live_pages == live_before, "multi-cluster fat32_write leaked pages");

    /* Re-open and verify persisted size, cluster chain, and contents. */
    vfile_t *reopened = fat32_open("SUBDIR/created_multi_cluster_lfn_file.txt", mnt);
    T_ASSERT(reopened != 0 && reopened->size == 10000u, "re-opened created LFN file size mismatch");
    memclr((char *)read_buf, 10000u);
    T_ASSERT(fat32_read(reopened, read_buf, 0, 10000u) == 10000, "read back created LFN failed");
    for (uint32_t i = 0; i < 10000u; i++) {
        T_ASSERT(read_buf[i] == io_buf[i], "created LFN round-trip byte mismatch");
    }
    uint32_t lfn_first_cluster = ((fat_open_file_t *)reopened->private)->first_cluster;
    T_ASSERT(lfn_first_cluster >= 2u, "created LFN file must have allocated cluster");

    /* 6f. fat32_delete: non-empty dir fails, '.'/'..' fail, files delete & free clusters, empty dir deletes. */
    T_ASSERT(fat32_delete(mnt, ".") == -1 && fat32_delete(mnt, "..") == -1,
             "deleting . or .. must fail");
    T_ASSERT(fat32_delete(mnt, "SUBDIR") == -1, "deleting non-empty SUBDIR must fail");

    T_ASSERT(fat32_delete(mnt, "SUBDIR/created_multi_cluster_lfn_file.txt") == 0,
             "delete LFN file failed");
    T_ASSERT(fat32_open("SUBDIR/created_multi_cluster_lfn_file.txt", mnt) == 0,
             "deleted LFN file should not open");
    T_ASSERT(fat32_get_next_cluster(lfn_first_cluster, mnt->id) == 0,
             "deleted LFN file first cluster was not freed in FAT");

    T_ASSERT(fat32_delete(subdir, "NEW83.TXT") == 0, "delete NEW83.TXT failed");
    T_ASSERT(fat32_delete(subdir, "NESTED.TXT") == 0, "delete NESTED.TXT failed");
    T_ASSERT(fat32_get_next_cluster(6, mnt->id) == 0, "NESTED.TXT cluster 6 not freed");

    /* SUBDIR is now empty (only . and ..), so deletion must succeed and free cluster 4. */
    T_ASSERT(fat32_delete(mnt, "SUBDIR") == 0, "delete empty SUBDIR failed");
    T_ASSERT(fat32_open("SUBDIR", mnt) == 0, "deleted SUBDIR still accessible");
    T_ASSERT(fat32_get_next_cluster(4, mnt->id) == 0, "SUBDIR cluster 4 not freed");

    /* 6g. Unmount flushes dirty FAT cache back to disk_buf and clears fileops. */
    T_ASSERT(fat32_unmount(mnt) == 0, "fat32_unmount /sys failed");
    T_ASSERT(mnt->fileops == 0 && mnt->private == 0, "unmount did not detach mountfile");
    T_ASSERT(disk_fat_table()[4] == 0 && disk_fat_table()[6] == 0 && disk_fat_table()[lfn_first_cluster] == 0,
             "unmount did not flush freed FAT entries to disk");
    T_ASSERT(fat32_unmount(mnt) == -1, "double unmount must return -1");
    heap_verify_all_guards();
}

/* -------------------------------------------------------------------------
 * Test 7: Issue #132 - FAT cache byte-offset (block_size_bytes == 0),
 *         FAT1 clamping (< 64 KiB and partial last window), backup FAT2
 *         sync, immediate write-through on dirty, FSInfo sync, fat32_close()
 * ------------------------------------------------------------------------- */
static void test_issue_132_fat_cache_and_flush(void) {
    t_puts("  [7] Issue #132: block_size_bytes=0, FAT1 clamping, FAT2 + FSInfo write-through, partial window\n");

    /* 7a. Small FAT (16 sectors = 8 KiB < 64 KiB) with 2 FAT copies and block_size_bytes == 0 */
    const uint32_t small_spf = 16u; /* 8192 B = 2048 FAT entries */
    const uint32_t small_fat_bytes = small_spf * SECTOR_SIZE;
    const uint32_t fat1_off = RESERVED_SECTORS * SECTOR_SIZE;
    const uint32_t fat2_off = (RESERVED_SECTORS + small_spf) * SECTOR_SIZE;
    const uint32_t data_off = (RESERVED_SECTORS + 2u * small_spf) * SECTOR_SIZE;

    g_spc = 8u; /* 4096 B clusters */
    memclr((char *)disk_buf, sizeof(disk_buf));

    fat32_bpb_t *bpb = (fat32_bpb_t *)disk_buf;
    bpb->bytes_per_sector = SECTOR_SIZE;
    bpb->sectors_per_cluster = 8;
    bpb->reserved_sectors = RESERVED_SECTORS;
    bpb->fat_count = 2;
    bpb->sector_count = DISK_SIZE_BYTES / SECTOR_SIZE;
    bpb->sectors_per_fat = small_spf;
    bpb->root_dir_cluster = 2;
    bpb->fsinfo_sector = 1;
    bpb->signature = 0x29;
    bpb->bootable_sig = 0xAA55;

    fsinfo_t *fsi = (fsinfo_t *)(disk_buf + SECTOR_SIZE);
    fsi->lead_sig = FAT32_FSINFO_LEAD_SIG;
    fsi->sig2 = FAT32_FSINFO_SIG2;
    fsi->first_free_cluster = 4;
    fsi->last_free_cluster_count = 0xFFFFFFFFu;
    fsi->trail_sig = FAT32_FSINFO_TRAIL_SIG;

    uint32_t *fat1 = (uint32_t *)(disk_buf + fat1_off);
    uint32_t *fat2 = (uint32_t *)(disk_buf + fat2_off);
    fat1[0] = fat2[0] = 0x0FFFFFF8u;
    fat1[1] = fat2[1] = FAT32_EOC;
    fat1[2] = fat2[2] = FAT32_EOC; /* root dir */
    fat1[3] = fat2[3] = FAT32_EOC; /* sentinel data cluster */

    /* Fill sentinel cluster 3 with 0xD7 to catch any FAT overrun into data region. */
    uint8_t *sentinel_c3 = disk_buf + data_off + 4096u;
    for (uint32_t i = 0; i < 4096u; i++) {
        sentinel_c3[i] = 0xD7u;
    }

    /* Save BPB snapshot to verify mount_src->block_size_bytes == 0 never touches BPB. */
    uint8_t saved_bpb[512];
    memcpy((char *)disk_buf, (char *)saved_bpb, 512);

    memclr((char *)&disk_dev, sizeof(disk_dev));
    disk_dev.block_size_bytes = 0; /* Simulates part_mgr partition node */
    disk_dev.size = DISK_SIZE_BYTES;

    reset_io_telemetry();
    vfile_t *mnt = mount_formatted_disk("/mnt132");
    fat_mount_t *fm = &fat32_mounts[mnt->id];

    T_ASSERT(fm->fat_cache_size == small_fat_bytes / sizeof(uint32_t),
             "#132 fat_cache_size must be clamped to small FAT1 entry count");
    T_ASSERT(last_read_offset == fat1_off && last_read_count == small_fat_bytes,
             "#132 recache read wrong offset or did not clamp to FAT1 bytes");
    T_ASSERT(fat32_get_next_cluster(5000u, mnt->id) == FAT32_EOC,
             "#132 OOB cluster lookup past FAT1 must return FAT32_EOC");
    /* Re-populate window 0 and verify OOB did not leave cache broken. */
    T_ASSERT(fat32_get_next_cluster(2u, mnt->id) == FAT32_EOC,
             "#132 cluster 2 lookup after OOB failed");

    uint32_t init_free = fm->last_free_cluster_count;
    T_ASSERT(init_free > 10u && init_free != 0xFFFFFFFFu, "#132 initial free count invalid");

    /* 7b. Direct root create (#129) + multi-cluster write: verify immediate write-through BEFORE unmount! */
    vfile_t *f = fat32_create(mnt, "WT132.BIN", FS_FILE_ARCHIVE);
    T_ASSERT(f != 0, "#132/#129 fat32_create in root failed");

    for (uint32_t i = 0; i < 10000u; i++) {
        io_buf[i] = (uint8_t)((i * 29u + 3u) & 0xFFu);
    }
    uint32_t live_before = heap_live_pages;
    T_ASSERT(fat32_write(f, io_buf, 0, 10000u) == 10000, "#132 3-cluster write failed");
    T_ASSERT(heap_live_pages == live_before, "#132 write-through leaked pages");
    T_ASSERT(fm->flags.cache_dirty == 0 && fm->flags.fs_info_dirty == 0,
             "#132 cache_dirty/fs_info_dirty must be 0 after write-through");

    uint32_t c0 = ((fat_open_file_t *)f->private)->first_cluster;
    T_ASSERT(c0 >= 4u, "#132 unexpected first cluster");
    uint32_t c1 = fat1[c0];
    uint32_t c2 = fat1[c1];
    T_ASSERT(c1 >= 4u && c1 < FAT32_EOC_MIN, "#132 FAT1 cluster 0 link not flushed immediately");
    T_ASSERT(c2 >= 4u && c2 < FAT32_EOC_MIN, "#132 FAT1 cluster 1 link not flushed immediately");
    T_ASSERT(fat1[c2] == FAT32_EOC, "#132 FAT1 cluster 2 EOC not flushed immediately");
    T_ASSERT(fat2[c0] == c1 && fat2[c1] == c2 && fat2[c2] == FAT32_EOC,
             "#132 backup FAT2 was not updated identically to FAT1");
    T_ASSERT(fsi->last_free_cluster_count == init_free - 3u,
             "#132 on-disk FSInfo free count not decremented by 3");

    /* Delete file and verify immediate write-through frees both FAT1, FAT2, and restores FSInfo! */
    T_ASSERT(fat32_delete(mnt, "WT132.BIN") == 0, "#132 fat32_delete failed");
    T_ASSERT(fat1[c0] == 0 && fat1[c1] == 0 && fat1[c2] == 0,
             "#132 FAT1 freed entries not flushed immediately on delete");
    T_ASSERT(fat2[c0] == 0 && fat2[c1] == 0 && fat2[c2] == 0,
             "#132 backup FAT2 freed entries not flushed immediately on delete");
    T_ASSERT(fsi->last_free_cluster_count == init_free,
             "#132 on-disk FSInfo free count not restored after delete");
    T_ASSERT(fsi->first_free_cluster <= c0,
             "#132 on-disk FSInfo first_free_cluster hint not updated after delete");

    /* 7c. Verify fat32_close() flushes manually dirtied cache/FSInfo with clamped byte count. */
    fm->fat_cache[10] = FAT32_EOC;
    fm->flags.cache_dirty = 1;
    fm->last_free_cluster_count = init_free - 1u;
    fm->flags.fs_info_dirty = 1;
    reset_io_telemetry();
    fat32_close(f);
    T_ASSERT(fm->flags.cache_dirty == 0 && fm->flags.fs_info_dirty == 0,
             "#132 fat32_close did not clear dirty flags");
    T_ASSERT(fat1[10] == FAT32_EOC && fat2[10] == FAT32_EOC,
             "#132 fat32_close did not flush to both FAT1 and FAT2");
    T_ASSERT(fsi->last_free_cluster_count == init_free - 1u,
             "#132 fat32_close did not flush FSInfo");

    /* BPB and sentinel data cluster must be 100% intact. */
    for (uint32_t i = 0; i < 512u; i++) {
        T_ASSERT(disk_buf[i] == saved_bpb[i], "#132 BPB sector was corrupted!");
    }
    for (uint32_t i = 0; i < 4096u; i++) {
        T_ASSERT(sentinel_c3[i] == 0xD7u, "#132 FAT flush overran into data cluster 3!");
    }
    T_ASSERT(fat32_unmount(mnt) == 0, "#132 unmount /mnt132 failed");

    /* 7d. Multi-window FAT (140 sectors = 71680 B = 64 KiB + 6 KiB) partial final window clamp */
    const uint32_t big_spf = 140u; /* 71680 B: window 0 = 65536 B, window 1 = 6144 B */
    const uint32_t big_fat1_off = RESERVED_SECTORS * SECTOR_SIZE;
    const uint32_t big_fat2_off = (RESERVED_SECTORS + big_spf) * SECTOR_SIZE;
    const uint32_t big_data_off = (RESERVED_SECTORS + 2u * big_spf) * SECTOR_SIZE;

    memclr((char *)disk_buf, sizeof(disk_buf));
    bpb = (fat32_bpb_t *)disk_buf;
    bpb->bytes_per_sector = SECTOR_SIZE;
    bpb->sectors_per_cluster = 8;
    bpb->reserved_sectors = RESERVED_SECTORS;
    bpb->fat_count = 2;
    bpb->sector_count = DISK_SIZE_BYTES / SECTOR_SIZE;
    bpb->sectors_per_fat = big_spf;
    bpb->root_dir_cluster = 2;
    bpb->fsinfo_sector = 1;
    bpb->signature = 0x29;
    bpb->bootable_sig = 0xAA55;

    fsi = (fsinfo_t *)(disk_buf + SECTOR_SIZE);
    fsi->lead_sig = FAT32_FSINFO_LEAD_SIG;
    fsi->sig2 = FAT32_FSINFO_SIG2;
    fsi->first_free_cluster = 3;
    fsi->last_free_cluster_count = 100;
    fsi->trail_sig = FAT32_FSINFO_TRAIL_SIG;

    uint32_t *bfat1 = (uint32_t *)(disk_buf + big_fat1_off);
    uint32_t *bfat2 = (uint32_t *)(disk_buf + big_fat2_off);
    bfat1[0] = bfat2[0] = 0x0FFFFFF8u;
    bfat1[1] = bfat2[1] = FAT32_EOC;
    bfat1[2] = bfat2[2] = FAT32_EOC;

    uint8_t *after_fat2 = disk_buf + big_data_off;
    for (uint32_t i = 0; i < 4096u; i++) {
        after_fat2[i] = 0xE9u;
    }

    disk_dev.block_size_bytes = 0;
    vfile_t *mnt2 = mount_formatted_disk("/mnt132w");
    fat_mount_t *fm2 = &fat32_mounts[mnt2->id];

    reset_io_telemetry();
    T_ASSERT(fat32_get_next_cluster(16385u, mnt2->id) == 0, "#132 window-1 read failed");
    T_ASSERT(last_read_offset == big_fat1_off + 65536u && last_read_count == 6144u,
             "#132 partial final FAT window read was not clamped to 6144 B");
    T_ASSERT(fm2->fat_cache_size == 1536u, "#132 window-1 fat_cache_size mismatch");

    fat32_set_next_cluster(16385u, FAT32_EOC, mnt2->id);
    T_ASSERT(bfat1[16385u] == FAT32_EOC && bfat2[16385u] == FAT32_EOC,
             "#132 window-1 write-through did not update FAT1 and FAT2");

    /* Force full-window flush of partial window 1 on unmount and verify exact 6144 B clamp. */
    fm2->flags.cache_dirty = 1;
    reset_io_telemetry();
    T_ASSERT(fat32_unmount(mnt2) == 0, "#132 unmount /mnt132w failed");
    T_ASSERT(io_write_calls == 2u && last_write_count == 6144u,
             "#132 partial final FAT window flush wrote wrong size or copy count");
    for (uint32_t i = 0; i < 4096u; i++) {
        T_ASSERT(after_fat2[i] == 0xE9u, "#132 partial final window flush overran FAT2 into data!");
    }
    heap_verify_all_guards();
}

void test_main(void) {
    t_serial_init();
    t_puts("TEST fat32: verifying issue #128 (dirent_writeback), #132 (FAT cache/flush), and general FAT32 behavior\n");

    T_ASSERT((uintptr_t)_test_end < 0x00400000u,
             "test binary exceeds 4 MiB identity-mapped region in harness/boot.s");

    init(fake_api, 0);
    T_ASSERT(fat32_mounts != 0, "init() did not allocate fat32_mounts");

    test_writeback_large_cluster();
    test_writeback_small_cluster(1, "/mnt512");
    test_writeback_small_cluster(4, "/mnt2k");
    test_writeback_multicluster_dir();
    test_writeback_errors_and_oom();
    test_writeback_64bit_offset();
    test_general_fat32_behavior();
    test_issue_132_fat_cache_and_flush();

    t_printf("Summary: malloc_calls=%u free_calls=%u live_pages=%u\n",
             heap_malloc_calls, heap_free_calls, heap_live_pages);
    t_pass("issue #128, #132, and general FAT32 checks passed");
}
'''


def main():
    tc = get_toolchain()
    tmp = make_temp_dir("kimisos-fat32-")
    try:
        boot_o = tmp / "boot.o"
        compile_nasm(tc, REPO_ROOT / "tests/harness/boot.s", boot_o, fmt="elf32")

        str_o = tmp / "string.o"
        run_cmd([
            tc["cc"], "-g", "-c", "-m32", "-fno-pie", "-mno-sse", "-O2",
            "-ffreestanding", "-nostdlib", "-fno-stack-protector",
            str(REPO_ROOT / "src/kernel/system/string.c"), "-o", str(str_o),
        ])

        test_c = tmp / "test_fat32.c"
        test_c.write_text(TEST_C)
        test_o = tmp / "test_fat32.o"
        run_cmd([
            tc["cc"], "-g", "-c", "-m32", "-fno-pie", "-mno-sse", "-O2",
            "-ffreestanding", "-nostdlib", "-fno-stack-protector",
            "-Wno-int-to-pointer-cast", "-Wno-pointer-to-int-cast",
            "-Wno-incompatible-pointer-types", "-Wno-address-of-packed-member",
            "-Wno-discarded-qualifiers",
            "-I", str(REPO_ROOT / "tests/harness"),
            "-I", str(REPO_ROOT / "src"),
            "-I", str(REPO_ROOT / "src/kernel"),
            str(test_c), "-o", str(test_o),
        ])

        elf = tmp / "test_fat32.elf"
        run_cmd([
            tc["ld"], "-T", str(REPO_ROOT / "tests/harness/harness.ld"),
            str(boot_o), str(str_o), str(test_o),
            "-melf_i386", "-o", str(elf), "-static",
        ])

        rc, out, timed_out = run_qemu(["-kernel", str(elf), "-m", "64m", "-smp", "1"], timeout=10)
        print(out)
        if timed_out:
            print("FAT32 RESULT: FAIL (QEMU timed out)")
            return 1
        if rc == EXIT_PASS and "TEST_RESULT=PASS" in out:
            print("FAT32 RESULT: PASS")
            return 0
        print(f"FAT32 RESULT: FAIL (rc={rc})")
        return 1
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
