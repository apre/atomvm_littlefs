/*
 * This file is part of atomvm_littlefs.
 *
 * SPDX-License-Identifier: Apache-2.0 OR LGPL-2.1-or-later
 */

/*
 * LittleFS on a RAM "disk" (PSRAM if available), registered in the ESP-IDF VFS.
 *
 * joltwallet/littlefs 1.22.3 only mounts flash partitions (and SD cards) on ESP-IDF 5.x: block
 * devices (esp_blockdev) need ESP-IDF 6. So this file runs the LittleFS core (lfs_*, compiled by
 * joltwallet/littlefs) on a RAM buffer and registers its own small VFS driver.
 */

#ifndef RAM_FS_H
#define RAM_FS_H

#include <stdbool.h>
#include <stddef.h>

// Block size of the RAM disk: reads and writes are memcpy, so small blocks only save space.
#define RAM_FS_BLOCK_SIZE 512
#define RAM_FS_MIN_SIZE (32 * 1024)
#define RAM_FS_MAX_SIZE (4 * 1024 * 1024)
#define RAM_FS_MAX_MOUNTS 4

struct RamFs;

typedef enum
{
    RamFsOk = 0,
    RamFsAlreadyMounted,
    RamFsTooManyMounts,
    RamFsNoMem,
    RamFsMountFailed
} RamFsResult;

// Allocates `size` bytes (rounded down to the block size), formats and mounts them on `path`.
RamFsResult ram_fs_mount(const char *path, size_t size, struct RamFs **out);
// Unmounts and frees the memory. Returns false if it was not mounted.
bool ram_fs_unmount(struct RamFs *fs);
bool ram_fs_info(struct RamFs *fs, size_t *total, size_t *used);

#endif
