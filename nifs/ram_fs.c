/*
 * This file is part of atomvm_littlefs.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *    http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 *
 * SPDX-License-Identifier: Apache-2.0 OR LGPL-2.1-or-later
 */

/*
 * LittleFS on a RAM buffer, with a minimal ESP-IDF VFS driver (see ram_fs.h).
 *
 * Mounts live in a small static table, never freed: the VFS context pointer of a mount stays valid
 * even if a call races with the unmount (it then fails with ENODEV). One mutex serialises every
 * operation on every RAM mount: they are memcpy, so contention is short.
 */

#include <sdkconfig.h>

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_vfs.h>

#include "littlefs/lfs.h"

#include "ram_fs.h"

#define TAG "atomvm_littlefs"
#define MAX_FILES 8

struct RamDir
{
    DIR dir; // must be first: the VFS hands this pointer back
    lfs_dir_t lfs_dir;
    struct dirent entry;
};

struct RamFs
{
    bool used; // slot taken (mounted)
    char path[ESP_VFS_PATH_MAX + 1];
    uint8_t *storage;
    lfs_t lfs;
    struct lfs_config cfg;
    lfs_file_t *files[MAX_FILES];
};

static struct RamFs mounts[RAM_FS_MAX_MOUNTS];
static pthread_mutex_t ram_lock = PTHREAD_MUTEX_INITIALIZER;

// ---------------------------------------------------------------------------------------------
// Block device: the RAM buffer

static int bd_read(const struct lfs_config *c, lfs_block_t block, lfs_off_t off, void *buffer,
    lfs_size_t size)
{
    struct RamFs *fs = c->context;
    memcpy(buffer, fs->storage + (size_t) block * c->block_size + off, size);
    return 0;
}

static int bd_prog(const struct lfs_config *c, lfs_block_t block, lfs_off_t off,
    const void *buffer, lfs_size_t size)
{
    struct RamFs *fs = c->context;
    memcpy(fs->storage + (size_t) block * c->block_size + off, buffer, size);
    return 0;
}

static int bd_erase(const struct lfs_config *c, lfs_block_t block)
{
    // RAM needs no erase; LittleFS does not rely on the erased value
    (void) c;
    (void) block;
    return 0;
}

static int bd_sync(const struct lfs_config *c)
{
    (void) c;
    return 0;
}

// ---------------------------------------------------------------------------------------------
// Helpers

static int lfs_to_errno(int err)
{
    switch (err) {
        case LFS_ERR_NOENT:
            return ENOENT;
        case LFS_ERR_EXIST:
            return EEXIST;
        case LFS_ERR_NOTDIR:
            return ENOTDIR;
        case LFS_ERR_ISDIR:
            return EISDIR;
        case LFS_ERR_NOTEMPTY:
            return ENOTEMPTY;
        case LFS_ERR_BADF:
            return EBADF;
        case LFS_ERR_FBIG:
            return EFBIG;
        case LFS_ERR_INVAL:
            return EINVAL;
        case LFS_ERR_NOSPC:
            return ENOSPC;
        case LFS_ERR_NOMEM:
            return ENOMEM;
        case LFS_ERR_NAMETOOLONG:
            return ENAMETOOLONG;
        default:
            return EIO;
    }
}

// Sets errno from a negative LittleFS code and returns -1; returns a non-negative value unchanged.
static int check(int res)
{
    if (res < 0) {
        errno = lfs_to_errno(res);
        return -1;
    }
    return res;
}

// The VFS strips the mount point: "/ram" gives "", "/ram/a" gives "/a".
static const char *fs_path(const char *path)
{
    return path[0] ? path : "/";
}

// Takes the lock; false (errno = ENODEV, lock released) if the mount has gone.
static bool enter(struct RamFs *fs)
{
    pthread_mutex_lock(&ram_lock);
    if (!fs->used) {
        pthread_mutex_unlock(&ram_lock);
        errno = ENODEV;
        return false;
    }
    return true;
}

static void leave(void)
{
    pthread_mutex_unlock(&ram_lock);
}

static lfs_file_t *file_of(struct RamFs *fs, int fd)
{
    if (fd < 0 || fd >= MAX_FILES) {
        return NULL;
    }
    return fs->files[fd];
}

#define ENTER_FILE(fs, fd, file)       \
    if (!enter(fs)) {                  \
        return -1;                     \
    }                                  \
    lfs_file_t *file = file_of(fs, fd); \
    if (file == NULL) {                \
        leave();                       \
        errno = EBADF;                 \
        return -1;                     \
    }

// ---------------------------------------------------------------------------------------------
// VFS operations

static int vfs_open(void *ctx, const char *path, int flags, int mode)
{
    (void) mode;
    struct RamFs *fs = ctx;
    int lfs_flags;
    switch (flags & O_ACCMODE) {
        case O_WRONLY:
            lfs_flags = LFS_O_WRONLY;
            break;
        case O_RDWR:
            lfs_flags = LFS_O_RDWR;
            break;
        default:
            lfs_flags = LFS_O_RDONLY;
            break;
    }
    if (flags & O_CREAT) {
        lfs_flags |= LFS_O_CREAT;
    }
    if (flags & O_EXCL) {
        lfs_flags |= LFS_O_EXCL;
    }
    if (flags & O_TRUNC) {
        lfs_flags |= LFS_O_TRUNC;
    }
    if (flags & O_APPEND) {
        lfs_flags |= LFS_O_APPEND;
    }

    if (!enter(fs)) {
        return -1;
    }
    int fd = -1;
    for (int i = 0; i < MAX_FILES; i++) {
        if (fs->files[i] == NULL) {
            fd = i;
            break;
        }
    }
    if (fd < 0) {
        leave();
        errno = ENFILE;
        return -1;
    }
    lfs_file_t *file = calloc(1, sizeof(lfs_file_t));
    if (file == NULL) {
        leave();
        errno = ENOMEM;
        return -1;
    }
    int res = lfs_file_open(&fs->lfs, file, fs_path(path), lfs_flags);
    if (res < 0) {
        free(file);
        leave();
        return check(res);
    }
    fs->files[fd] = file;
    leave();
    return fd;
}

static int vfs_close(void *ctx, int fd)
{
    struct RamFs *fs = ctx;
    ENTER_FILE(fs, fd, file);
    int res = lfs_file_close(&fs->lfs, file);
    free(file);
    fs->files[fd] = NULL;
    leave();
    return check(res) < 0 ? -1 : 0;
}

static ssize_t vfs_read(void *ctx, int fd, void *dst, size_t size)
{
    struct RamFs *fs = ctx;
    ENTER_FILE(fs, fd, file);
    int res = lfs_file_read(&fs->lfs, file, dst, size);
    leave();
    return check(res);
}

static ssize_t vfs_write(void *ctx, int fd, const void *data, size_t size)
{
    struct RamFs *fs = ctx;
    ENTER_FILE(fs, fd, file);
    int res = lfs_file_write(&fs->lfs, file, data, size);
    leave();
    return check(res);
}

static off_t vfs_lseek(void *ctx, int fd, off_t offset, int whence)
{
    struct RamFs *fs = ctx;
    int lfs_whence;
    switch (whence) {
        case SEEK_SET:
            lfs_whence = LFS_SEEK_SET;
            break;
        case SEEK_CUR:
            lfs_whence = LFS_SEEK_CUR;
            break;
        case SEEK_END:
            lfs_whence = LFS_SEEK_END;
            break;
        default:
            errno = EINVAL;
            return -1;
    }
    ENTER_FILE(fs, fd, file);
    int res = lfs_file_seek(&fs->lfs, file, offset, lfs_whence);
    leave();
    return check(res);
}

static int vfs_fstat(void *ctx, int fd, struct stat *st)
{
    struct RamFs *fs = ctx;
    ENTER_FILE(fs, fd, file);
    int res = lfs_file_size(&fs->lfs, file);
    leave();
    if (check(res) < 0) {
        return -1;
    }
    memset(st, 0, sizeof(*st));
    st->st_mode = S_IFREG | 0666;
    st->st_size = res;
    st->st_blksize = RAM_FS_BLOCK_SIZE;
    return 0;
}

static int vfs_fsync(void *ctx, int fd)
{
    struct RamFs *fs = ctx;
    ENTER_FILE(fs, fd, file);
    int res = lfs_file_sync(&fs->lfs, file);
    leave();
    return check(res) < 0 ? -1 : 0;
}

static int vfs_ftruncate(void *ctx, int fd, off_t length)
{
    struct RamFs *fs = ctx;
    if (length < 0) {
        errno = EINVAL;
        return -1;
    }
    ENTER_FILE(fs, fd, file);
    int res = lfs_file_truncate(&fs->lfs, file, length);
    leave();
    return check(res) < 0 ? -1 : 0;
}

static int vfs_stat(void *ctx, const char *path, struct stat *st)
{
    struct RamFs *fs = ctx;
    struct lfs_info info;
    if (!enter(fs)) {
        return -1;
    }
    int res = lfs_stat(&fs->lfs, fs_path(path), &info);
    leave();
    if (check(res) < 0) {
        return -1;
    }
    memset(st, 0, sizeof(*st));
    if (info.type == LFS_TYPE_DIR) {
        st->st_mode = S_IFDIR | 0777;
    } else {
        st->st_mode = S_IFREG | 0666;
        st->st_size = info.size;
    }
    st->st_blksize = RAM_FS_BLOCK_SIZE;
    return 0;
}

static int vfs_unlink(void *ctx, const char *path)
{
    struct RamFs *fs = ctx;
    struct lfs_info info;
    if (!enter(fs)) {
        return -1;
    }
    int res = lfs_stat(&fs->lfs, fs_path(path), &info);
    if (res == 0 && info.type == LFS_TYPE_DIR) {
        res = LFS_ERR_ISDIR;
    } else if (res == 0) {
        res = lfs_remove(&fs->lfs, fs_path(path));
    }
    leave();
    return check(res) < 0 ? -1 : 0;
}

static int vfs_rmdir(void *ctx, const char *path)
{
    struct RamFs *fs = ctx;
    struct lfs_info info;
    if (!enter(fs)) {
        return -1;
    }
    int res = lfs_stat(&fs->lfs, fs_path(path), &info);
    if (res == 0 && info.type != LFS_TYPE_DIR) {
        res = LFS_ERR_NOTDIR;
    } else if (res == 0 && !strcmp(fs_path(path), "/")) {
        res = LFS_ERR_INVAL; // the root
    } else if (res == 0) {
        res = lfs_remove(&fs->lfs, fs_path(path));
    }
    leave();
    return check(res) < 0 ? -1 : 0;
}

static int vfs_rename(void *ctx, const char *src, const char *dst)
{
    struct RamFs *fs = ctx;
    if (!enter(fs)) {
        return -1;
    }
    int res = lfs_rename(&fs->lfs, fs_path(src), fs_path(dst));
    leave();
    return check(res) < 0 ? -1 : 0;
}

static int vfs_mkdir(void *ctx, const char *path, mode_t mode)
{
    (void) mode;
    struct RamFs *fs = ctx;
    if (!enter(fs)) {
        return -1;
    }
    int res = lfs_mkdir(&fs->lfs, fs_path(path));
    leave();
    return check(res) < 0 ? -1 : 0;
}

static DIR *vfs_opendir(void *ctx, const char *path)
{
    struct RamFs *fs = ctx;
    struct RamDir *d = calloc(1, sizeof(struct RamDir));
    if (d == NULL) {
        errno = ENOMEM;
        return NULL;
    }
    if (!enter(fs)) {
        free(d);
        return NULL;
    }
    int res = lfs_dir_open(&fs->lfs, &d->lfs_dir, fs_path(path));
    leave();
    if (check(res) < 0) {
        free(d);
        return NULL;
    }
    return &d->dir;
}

static struct dirent *vfs_readdir(void *ctx, DIR *pdir)
{
    struct RamFs *fs = ctx;
    struct RamDir *d = (struct RamDir *) pdir;
    struct lfs_info info;
    if (!enter(fs)) {
        return NULL;
    }
    int res = lfs_dir_read(&fs->lfs, &d->lfs_dir, &info);
    leave();
    if (res <= 0) {
        if (res < 0) {
            check(res);
        }
        return NULL; // end of directory: errno unchanged
    }
    d->entry.d_ino = 0;
    d->entry.d_type = info.type == LFS_TYPE_DIR ? DT_DIR : DT_REG;
    strlcpy(d->entry.d_name, info.name, sizeof(d->entry.d_name));
    return &d->entry;
}

static int vfs_closedir(void *ctx, DIR *pdir)
{
    struct RamFs *fs = ctx;
    struct RamDir *d = (struct RamDir *) pdir;
    int res = 0;
    pthread_mutex_lock(&ram_lock);
    if (fs->used) {
        res = lfs_dir_close(&fs->lfs, &d->lfs_dir);
    }
    pthread_mutex_unlock(&ram_lock);
    free(d);
    return check(res) < 0 ? -1 : 0;
}

static const esp_vfs_t ram_vfs = {
    .flags = ESP_VFS_FLAG_CONTEXT_PTR,
    .open_p = vfs_open,
    .close_p = vfs_close,
    .read_p = vfs_read,
    .write_p = vfs_write,
    .lseek_p = vfs_lseek,
    .fstat_p = vfs_fstat,
    .fsync_p = vfs_fsync,
    .stat_p = vfs_stat,
    .unlink_p = vfs_unlink,
    .rename_p = vfs_rename,
#ifdef CONFIG_VFS_SUPPORT_DIR
    .opendir_p = vfs_opendir,
    .readdir_p = vfs_readdir,
    .closedir_p = vfs_closedir,
    .mkdir_p = vfs_mkdir,
    .rmdir_p = vfs_rmdir,
    .ftruncate_p = vfs_ftruncate,
#endif
};

// ---------------------------------------------------------------------------------------------
// Mount / unmount

// Closes the open files, unmounts LittleFS and frees the RAM disk. Called with ram_lock held.
static void release(struct RamFs *fs)
{
    for (int i = 0; i < MAX_FILES; i++) {
        if (fs->files[i] != NULL) {
            lfs_file_close(&fs->lfs, fs->files[i]);
            free(fs->files[i]);
            fs->files[i] = NULL;
        }
    }
    lfs_unmount(&fs->lfs);
    heap_caps_free(fs->storage);
    fs->storage = NULL;
    fs->used = false;
}

RamFsResult ram_fs_mount(const char *path, size_t size, struct RamFs **out)
{
    size_t block_count = size / RAM_FS_BLOCK_SIZE;

    // Something already answers on this path (another RAM mount, /data, a sub-directory...)
    DIR *existing = opendir(path);
    if (existing != NULL) {
        closedir(existing);
        return RamFsAlreadyMounted;
    }

    pthread_mutex_lock(&ram_lock);
    struct RamFs *fs = NULL;
    for (int i = 0; i < RAM_FS_MAX_MOUNTS; i++) {
        if (mounts[i].used && !strcmp(mounts[i].path, path)) {
            pthread_mutex_unlock(&ram_lock);
            return RamFsAlreadyMounted;
        }
        if (!mounts[i].used && fs == NULL) {
            fs = &mounts[i];
        }
    }
    if (fs == NULL) {
        pthread_mutex_unlock(&ram_lock);
        return RamFsTooManyMounts;
    }

    uint8_t *storage = heap_caps_malloc(block_count * RAM_FS_BLOCK_SIZE, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (storage == NULL) {
        storage = heap_caps_malloc(block_count * RAM_FS_BLOCK_SIZE, MALLOC_CAP_DEFAULT);
        if (storage != NULL) {
            ESP_LOGW(TAG, "no PSRAM for %s, using %u bytes of internal RAM", path,
                (unsigned) (block_count * RAM_FS_BLOCK_SIZE));
        }
    }
    if (storage == NULL) {
        pthread_mutex_unlock(&ram_lock);
        return RamFsNoMem;
    }

    memset(fs, 0, sizeof(*fs));
    strlcpy(fs->path, path, sizeof(fs->path));
    fs->storage = storage;
    fs->cfg.context = fs;
    fs->cfg.read = bd_read;
    fs->cfg.prog = bd_prog;
    fs->cfg.erase = bd_erase;
    fs->cfg.sync = bd_sync;
    fs->cfg.read_size = 16;
    fs->cfg.prog_size = 16;
    fs->cfg.block_size = RAM_FS_BLOCK_SIZE;
    fs->cfg.block_count = block_count;
    fs->cfg.block_cycles = -1; // no wear levelling in RAM
    fs->cfg.cache_size = RAM_FS_BLOCK_SIZE;
    fs->cfg.lookahead_size = ((block_count + 63) / 64) * 8; // one bit per block
    fs->cfg.name_max = CONFIG_LITTLEFS_OBJ_NAME_LEN; // same limit as the flash file systems

    int res = lfs_format(&fs->lfs, &fs->cfg);
    if (res == 0) {
        res = lfs_mount(&fs->lfs, &fs->cfg);
    }
    if (res != 0) {
        ESP_LOGW(TAG, "LittleFS format/mount of %s failed (%d)", path, res);
        heap_caps_free(storage);
        pthread_mutex_unlock(&ram_lock);
        return RamFsMountFailed;
    }
    fs->used = true;

    esp_err_t err = esp_vfs_register(fs->path, &ram_vfs, fs);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "VFS registration of %s failed (%s)", path, esp_err_to_name(err));
        release(fs);
        pthread_mutex_unlock(&ram_lock);
        return err == ESP_ERR_NO_MEM ? RamFsTooManyMounts : RamFsMountFailed;
    }
    pthread_mutex_unlock(&ram_lock);
    ESP_LOGI(TAG, "%s mounted (LittleFS in RAM, %u bytes)", path,
        (unsigned) (block_count * RAM_FS_BLOCK_SIZE));
    *out = fs;
    return RamFsOk;
}

bool ram_fs_unmount(struct RamFs *fs)
{
    pthread_mutex_lock(&ram_lock);
    if (!fs->used) {
        pthread_mutex_unlock(&ram_lock);
        return false;
    }
    esp_err_t err = esp_vfs_unregister(fs->path);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "VFS unregistration of %s failed (%s)", fs->path, esp_err_to_name(err));
    }
    release(fs);
    pthread_mutex_unlock(&ram_lock);
    ESP_LOGI(TAG, "%s unmounted, memory freed", fs->path);
    return true;
}

bool ram_fs_info(struct RamFs *fs, size_t *total, size_t *used)
{
    pthread_mutex_lock(&ram_lock);
    if (!fs->used) {
        pthread_mutex_unlock(&ram_lock);
        return false;
    }
    lfs_ssize_t blocks = lfs_fs_size(&fs->lfs);
    *total = fs->cfg.block_count * fs->cfg.block_size;
    *used = blocks < 0 ? 0 : (size_t) blocks * fs->cfg.block_size;
    pthread_mutex_unlock(&ram_lock);
    return true;
}
