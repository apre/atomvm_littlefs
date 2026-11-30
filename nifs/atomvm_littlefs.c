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
 * LittleFS for AtomVM on ESP32: NIFs of the `littlefs` Erlang module.
 *
 * The file system is mounted in the ESP-IDF VFS (joltwallet/littlefs), so the paths given to these
 * NIFs are ordinary VFS paths (for instance "/data/conf.bin"), and AtomVM's own `atomvm:posix_*`
 * functions work on the same files.
 *
 * littlefs:mount_ram/2 mounts a LittleFS on a RAM disk instead (ram_fs.c), with the same paths and
 * the same file functions.
 *
 * All the functions below run on the calling scheduler and block it while the flash is accessed.
 */

#include <sdkconfig.h>

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <esp_err.h>
#include <esp_littlefs.h>
#include <esp_log.h>

#include <context.h>
#include <defaultatoms.h>
#include <erl_nif.h>
#include <erl_nif_priv.h>
#include <globalcontext.h>
#include <interop.h>
#include <memory.h>
#include <nifs.h>
#include <term.h>

#include "esp32_sys.h"

#include "ram_fs.h"

#define TAG "atomvm_littlefs"

// Suffix of the temporary file used by write_file/2 (same directory as the target, then rename/2).
#define TMP_SUFFIX ".tmp~"
#define IO_CHUNK 4096

struct LittleFSMount
{
    char *label;
    char *base_path;
    bool mounted;
    bool is_ram; // mount_ram/2
    struct RamFs *ram; // RAM file system while mounted, else NULL (its slot may be reused)
};

static ErlNifResourceType *mount_resource_type;
static pthread_mutex_t mount_lock = PTHREAD_MUTEX_INITIALIZER;

// ---------------------------------------------------------------------------------------------
// Terms

static term make_atom(GlobalContext *glb, const char *name)
{
    // AtomString: length byte followed by the characters
    char buf[32];
    size_t len = strlen(name);
    if (len > sizeof(buf) - 1) {
        len = sizeof(buf) - 1;
    }
    buf[0] = (char) len;
    memcpy(buf + 1, name, len);
    // copie : la table des atomes garde le pointeur d'un nouvel atome, et buf est sur la pile
    int index = globalcontext_insert_atom_maybe_copy(glb, (AtomString) buf, 1);
    return term_from_atom_index(index);
}

static const char *errno_name(int err)
{
    switch (err) {
        case EACCES:
            return "eacces";
        case EBADF:
            return "ebadf";
        case EBUSY:
            return "ebusy";
        case EEXIST:
            return "eexist";
        case EFBIG:
            return "efbig";
        case EINVAL:
            return "einval";
        case EIO:
            return "eio";
        case EISDIR:
            return "eisdir";
        case EMFILE:
            return "emfile";
        case ENAMETOOLONG:
            return "enametoolong";
        case ENFILE:
            return "enfile";
        case ENODEV:
            return "enodev";
        case ENOENT:
            return "enoent";
        case ENOMEM:
            return "enomem";
        case ENOSPC:
            return "enospc";
        case ENOTDIR:
            return "enotdir";
        case ENOTEMPTY:
            return "enotempty";
        case ENOTSUP:
            return "enotsup";
        case EPERM:
            return "eperm";
        case EROFS:
            return "erofs";
        case EXDEV:
            return "exdev";
        default:
            return "eio";
    }
}

static const char *esp_err_name(esp_err_t err)
{
    switch (err) {
        case ESP_ERR_NOT_FOUND:
            return "partition_not_found";
        case ESP_ERR_INVALID_STATE:
            return "already_mounted";
        case ESP_ERR_NO_MEM:
            return "enomem";
        case ESP_ERR_INVALID_ARG:
            return "einval";
        default:
            return "mount_failed";
    }
}

static term error_tuple(Context *ctx, const char *reason)
{
    if (UNLIKELY(memory_ensure_free(ctx, TUPLE_SIZE(2)) != MEMORY_GC_OK)) {
        RAISE_ERROR(OUT_OF_MEMORY_ATOM);
    }
    term t = term_alloc_tuple(2, &ctx->heap);
    term_put_tuple_element(t, 0, ERROR_ATOM);
    term_put_tuple_element(t, 1, make_atom(ctx->global, reason));
    return t;
}

static term errno_tuple(Context *ctx, int err)
{
    return error_tuple(ctx, errno_name(err));
}

// String argument (binary or charlist) → malloc'ed C string, or NULL (badarg).
static char *string_arg(term t)
{
    int ok;
    char *s = interop_term_to_string(t, &ok);
    if (!ok) {
        free(s);
        return NULL;
    }
    return s;
}

#define STRING_ARG(var, t)                 \
    char *var = string_arg(t);             \
    if (IS_NULL_PTR(var)) {                \
        RAISE_ERROR(BADARG_ATOM);          \
    }

static struct LittleFSMount *mount_arg(Context *ctx, term t)
{
    void *obj;
    if (!enif_get_resource(erl_nif_env_from_context(ctx), t, mount_resource_type, &obj)) {
        return NULL;
    }
    return (struct LittleFSMount *) obj;
}

// ---------------------------------------------------------------------------------------------
// Mount resource

static void mount_dtor(ErlNifEnv *caller_env, void *obj)
{
    UNUSED(caller_env);
    struct LittleFSMount *m = (struct LittleFSMount *) obj;

    if (m->is_ram) {
        pthread_mutex_lock(&mount_lock);
        if (m->ram != NULL) {
            ram_fs_unmount(m->ram);
            m->ram = NULL;
        }
        pthread_mutex_unlock(&mount_lock);
        free(m->base_path);
        return;
    }

    pthread_mutex_lock(&mount_lock);
    if (m->mounted) {
        esp_err_t err = esp_vfs_littlefs_unregister(m->label);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "unmount of %s failed in resource destructor (%s)", m->base_path,
                esp_err_to_name(err));
        } else {
            ESP_LOGI(TAG, "%s unmounted (resource released)", m->base_path);
        }
        m->mounted = false;
    }
    pthread_mutex_unlock(&mount_lock);

    free(m->label);
    free(m->base_path);
}

static const ErlNifResourceTypeInit mount_resource_type_init = {
    .members = 1,
    .dtor = mount_dtor
};

// littlefs:mount(PartitionLabel, Path) -> {ok, Ref} | {error, Reason}
static term nif_mount(Context *ctx, int argc, term argv[])
{
    UNUSED(argc);
    STRING_ARG(label, argv[0]);
    char *path = string_arg(argv[1]);
    if (IS_NULL_PTR(path)) {
        free(label);
        RAISE_ERROR(BADARG_ATOM);
    }

    struct LittleFSMount *m = enif_alloc_resource(mount_resource_type, sizeof(struct LittleFSMount));
    if (IS_NULL_PTR(m)) {
        free(label);
        free(path);
        RAISE_ERROR(OUT_OF_MEMORY_ATOM);
    }
    m->label = label;
    m->base_path = path;
    m->mounted = false;
    m->is_ram = false;
    m->ram = NULL;

    esp_vfs_littlefs_conf_t conf = {
        .base_path = path,
        .partition_label = label,
        .format_if_mount_failed = true,
        .dont_mount = false,
    };
    pthread_mutex_lock(&mount_lock);
    esp_err_t err = esp_vfs_littlefs_register(&conf);
    m->mounted = err == ESP_OK;
    pthread_mutex_unlock(&mount_lock);

    if (err != ESP_OK) {
        ESP_LOGW(TAG, "mount of partition %s on %s failed (%s)", label, path, esp_err_to_name(err));
        enif_release_resource(m); // destructor frees the strings
        return error_tuple(ctx, esp_err_name(err));
    }

    if (UNLIKELY(memory_ensure_free(ctx, TUPLE_SIZE(2) + TERM_BOXED_RESOURCE_SIZE) != MEMORY_GC_OK)) {
        enif_release_resource(m);
        RAISE_ERROR(OUT_OF_MEMORY_ATOM);
    }
    term ref = enif_make_resource(erl_nif_env_from_context(ctx), m);
    enif_release_resource(m); // the term now owns the resource
    term result = term_alloc_tuple(2, &ctx->heap);
    term_put_tuple_element(result, 0, OK_ATOM);
    term_put_tuple_element(result, 1, ref);
    return result;
}

// littlefs:mount_ram(Path, SizeBytes) -> {ok, Ref} | {error, Reason}
static term nif_mount_ram(Context *ctx, int argc, term argv[])
{
    UNUSED(argc);
    if (!term_is_integer(argv[1])) {
        RAISE_ERROR(BADARG_ATOM);
    }
    avm_int_t size = term_to_int(argv[1]);
    if (size < RAM_FS_MIN_SIZE || size > RAM_FS_MAX_SIZE) {
        RAISE_ERROR(BADARG_ATOM);
    }
    STRING_ARG(path, argv[0]);
    // VFS prefix: "/name", at most ESP_VFS_PATH_MAX (15) characters, no trailing slash
    size_t plen = strlen(path);
    if (plen < 2 || plen > 15 || path[0] != '/' || path[plen - 1] == '/') {
        free(path);
        RAISE_ERROR(BADARG_ATOM);
    }

    struct LittleFSMount *m = enif_alloc_resource(mount_resource_type, sizeof(struct LittleFSMount));
    if (IS_NULL_PTR(m)) {
        free(path);
        RAISE_ERROR(OUT_OF_MEMORY_ATOM);
    }
    m->label = NULL;
    m->base_path = path;
    m->mounted = false;
    m->is_ram = true;
    m->ram = NULL;

    struct RamFs *fs = NULL;
    RamFsResult res = ram_fs_mount(path, (size_t) size, &fs);
    if (res != RamFsOk) {
        enif_release_resource(m); // destructor frees the path
        switch (res) {
            case RamFsAlreadyMounted:
                return error_tuple(ctx, "already_mounted");
            case RamFsTooManyMounts:
                return error_tuple(ctx, "too_many_mounts");
            case RamFsNoMem:
                return error_tuple(ctx, "enomem");
            default:
                return error_tuple(ctx, "mount_failed");
        }
    }
    m->ram = fs; // not shared yet: no lock needed
    m->mounted = true;

    if (UNLIKELY(memory_ensure_free(ctx, TUPLE_SIZE(2) + TERM_BOXED_RESOURCE_SIZE) != MEMORY_GC_OK)) {
        enif_release_resource(m); // unmounts and frees the RAM disk
        RAISE_ERROR(OUT_OF_MEMORY_ATOM);
    }
    term ref = enif_make_resource(erl_nif_env_from_context(ctx), m);
    enif_release_resource(m);
    term result = term_alloc_tuple(2, &ctx->heap);
    term_put_tuple_element(result, 0, OK_ATOM);
    term_put_tuple_element(result, 1, ref);
    return result;
}

// littlefs:umount(Ref) -> ok | {error, not_mounted | Reason}
static term nif_umount(Context *ctx, int argc, term argv[])
{
    UNUSED(argc);
    struct LittleFSMount *m = mount_arg(ctx, argv[0]);
    if (IS_NULL_PTR(m)) {
        RAISE_ERROR(BADARG_ATOM);
    }
    if (m->is_ram) {
        pthread_mutex_lock(&mount_lock);
        bool was_mounted = m->ram != NULL;
        if (was_mounted) {
            ram_fs_unmount(m->ram);
            m->ram = NULL;
            m->mounted = false;
        }
        pthread_mutex_unlock(&mount_lock);
        return was_mounted ? OK_ATOM : error_tuple(ctx, "not_mounted");
    }
    pthread_mutex_lock(&mount_lock);
    esp_err_t err = ESP_ERR_INVALID_STATE;
    if (m->mounted) {
        err = esp_vfs_littlefs_unregister(m->label);
        if (err == ESP_OK) {
            m->mounted = false;
        }
    }
    bool was_unmounted = err == ESP_ERR_INVALID_STATE;
    pthread_mutex_unlock(&mount_lock);

    if (err == ESP_OK) {
        return OK_ATOM;
    }
    return error_tuple(ctx, was_unmounted ? "not_mounted" : esp_err_name(err));
}

// littlefs:format(PartitionLabel) -> ok | {error, Reason}
static term nif_format(Context *ctx, int argc, term argv[])
{
    UNUSED(argc);
    STRING_ARG(label, argv[0]);
    pthread_mutex_lock(&mount_lock);
    esp_err_t err = esp_littlefs_format(label);
    pthread_mutex_unlock(&mount_lock);
    free(label);
    if (err != ESP_OK) {
        return error_tuple(ctx, err == ESP_ERR_NOT_FOUND ? "partition_not_found" : "format_failed");
    }
    return OK_ATOM;
}

// littlefs:info(Ref) -> {ok, #{total => Bytes, used => Bytes}} | {error, not_mounted}
static term nif_info(Context *ctx, int argc, term argv[])
{
    UNUSED(argc);
    struct LittleFSMount *m = mount_arg(ctx, argv[0]);
    if (IS_NULL_PTR(m)) {
        RAISE_ERROR(BADARG_ATOM);
    }
    size_t total = 0, used = 0;
    bool mounted;
    esp_err_t err;
    pthread_mutex_lock(&mount_lock);
    if (m->is_ram) {
        mounted = m->ram != NULL && ram_fs_info(m->ram, &total, &used);
        err = ESP_OK;
    } else {
        mounted = m->mounted;
        err = mounted ? esp_littlefs_info(m->label, &total, &used) : ESP_ERR_INVALID_STATE;
    }
    pthread_mutex_unlock(&mount_lock);
    if (!mounted) {
        return error_tuple(ctx, "not_mounted");
    }
    if (err != ESP_OK) {
        return error_tuple(ctx, "eio");
    }

    if (UNLIKELY(memory_ensure_free(ctx, TUPLE_SIZE(2) + TERM_MAP_SIZE(2) + 2 * BOXED_INT64_SIZE)
            != MEMORY_GC_OK)) {
        RAISE_ERROR(OUT_OF_MEMORY_ATOM);
    }
    // map keys must be sorted: total < used
    term map = term_alloc_map(2, &ctx->heap);
    term_set_map_assoc(map, 0, make_atom(ctx->global, "total"),
        term_make_maybe_boxed_int64((avm_int64_t) total, &ctx->heap));
    term_set_map_assoc(map, 1, make_atom(ctx->global, "used"),
        term_make_maybe_boxed_int64((avm_int64_t) used, &ctx->heap));
    term result = term_alloc_tuple(2, &ctx->heap);
    term_put_tuple_element(result, 0, OK_ATOM);
    term_put_tuple_element(result, 1, map);
    return result;
}

// ---------------------------------------------------------------------------------------------
// Files

// littlefs:read_file(Path) -> {ok, Binary} | {error, Reason}
static term nif_read_file(Context *ctx, int argc, term argv[])
{
    UNUSED(argc);
    STRING_ARG(path, argv[0]);
    int fd = open(path, O_RDONLY);
    free(path);
    if (fd < 0) {
        return errno_tuple(ctx, errno);
    }
    struct stat st;
    if (fstat(fd, &st) != 0) {
        int err = errno;
        close(fd);
        return errno_tuple(ctx, err);
    }
    if (S_ISDIR(st.st_mode)) {
        close(fd);
        return errno_tuple(ctx, EISDIR);
    }
    size_t size = (size_t) st.st_size;

    if (UNLIKELY(memory_ensure_free(ctx, term_binary_heap_size(size) + TERM_BOXED_SUB_BINARY_SIZE
                     + 2 * TUPLE_SIZE(2))
            != MEMORY_GC_OK)) {
        close(fd);
        RAISE_ERROR(OUT_OF_MEMORY_ATOM);
    }
    term bin = term_create_uninitialized_binary(size, &ctx->heap, ctx->global);
    char *data = (char *) term_binary_data(bin);
    size_t done = 0;
    while (done < size) {
        size_t chunk = size - done;
        ssize_t n = read(fd, data + done, chunk);
        if (n < 0) {
            int err = errno;
            close(fd);
            term t = term_alloc_tuple(2, &ctx->heap);
            term_put_tuple_element(t, 0, ERROR_ATOM);
            term_put_tuple_element(t, 1, make_atom(ctx->global, errno_name(err)));
            return t;
        }
        if (n == 0) {
            break;
        }
        done += (size_t) n;
    }
    close(fd);
    if (done < size) {
        bin = term_alloc_sub_binary(bin, 0, done, &ctx->heap);
    }
    term result = term_alloc_tuple(2, &ctx->heap);
    term_put_tuple_element(result, 0, OK_ATOM);
    term_put_tuple_element(result, 1, bin);
    return result;
}

static int write_all(int fd, const char *data, size_t size)
{
    size_t done = 0;
    while (done < size) {
        size_t chunk = size - done;
        if (chunk > IO_CHUNK * 16) {
            chunk = IO_CHUNK * 16;
        }
        ssize_t n = write(fd, data + done, chunk);
        if (n < 0) {
            return errno;
        }
        if (n == 0) {
            return ENOSPC;
        }
        done += (size_t) n;
    }
    return 0;
}

// littlefs:write_file(Path, IoData) -> ok | {error, Reason}
//
// Atomic: the data goes to "<Path>.tmp~", which is synced, closed, then renamed over Path.
// LittleFS renames atomically, so after a power cut Path holds either the old or the new
// content, never a mix (a stale "<Path>.tmp~" may remain and is overwritten next time).
static term nif_write_file(Context *ctx, int argc, term argv[])
{
    UNUSED(argc);
    term data_term = argv[1];
    const char *data;
    size_t size;
    char *copy = NULL;
    if (term_is_binary(data_term)) {
        data = term_binary_data(data_term);
        size = term_binary_size(data_term);
    } else if (term_is_list(data_term)) {
        if (interop_iolist_size(data_term, &size) != InteropOk) {
            RAISE_ERROR(BADARG_ATOM);
        }
        copy = malloc(size > 0 ? size : 1);
        if (IS_NULL_PTR(copy)) {
            RAISE_ERROR(OUT_OF_MEMORY_ATOM);
        }
        if (interop_write_iolist(data_term, copy) != InteropOk) {
            free(copy);
            RAISE_ERROR(BADARG_ATOM);
        }
        data = copy;
    } else {
        RAISE_ERROR(BADARG_ATOM);
    }

    char *path = string_arg(argv[0]);
    if (IS_NULL_PTR(path)) {
        free(copy);
        RAISE_ERROR(BADARG_ATOM);
    }
    size_t plen = strlen(path);
    char *tmp = malloc(plen + sizeof(TMP_SUFFIX));
    if (IS_NULL_PTR(tmp)) {
        free(copy);
        free(path);
        RAISE_ERROR(OUT_OF_MEMORY_ATOM);
    }
    memcpy(tmp, path, plen);
    memcpy(tmp + plen, TMP_SUFFIX, sizeof(TMP_SUFFIX));

    int err = 0;
    struct stat st;
    if (stat(path, &st) == 0 && S_ISDIR(st.st_mode)) {
        err = EISDIR;
    }
    int fd = -1;
    if (!err) {
        fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd < 0) {
            err = errno;
        }
    }
    if (!err) {
        err = write_all(fd, data, size);
    }
    if (!err && fsync(fd) != 0) {
        err = errno;
    }
    if (fd >= 0 && close(fd) != 0 && !err) {
        err = errno;
    }
    if (!err && rename(tmp, path) != 0) {
        err = errno;
    }
    if (err && fd >= 0) {
        unlink(tmp);
    }
    free(tmp);
    free(path);
    free(copy);

    if (err) {
        return errno_tuple(ctx, err);
    }
    return OK_ATOM;
}

// littlefs:delete(Path) -> ok | {error, Reason}   (file, or empty directory)
static term nif_delete(Context *ctx, int argc, term argv[])
{
    UNUSED(argc);
    STRING_ARG(path, argv[0]);
    struct stat st;
    int res;
    if (stat(path, &st) != 0) {
        res = -1;
    } else if (S_ISDIR(st.st_mode)) {
        res = rmdir(path);
    } else {
        res = unlink(path);
    }
    int err = errno;
    free(path);
    if (res != 0) {
        return errno_tuple(ctx, err);
    }
    return OK_ATOM;
}

// littlefs:rename(From, To) -> ok | {error, Reason}   (replaces an existing file To, atomically)
static term nif_rename(Context *ctx, int argc, term argv[])
{
    UNUSED(argc);
    STRING_ARG(from, argv[0]);
    char *to = string_arg(argv[1]);
    if (IS_NULL_PTR(to)) {
        free(from);
        RAISE_ERROR(BADARG_ATOM);
    }
    int res = rename(from, to);
    int err = errno;
    free(from);
    free(to);
    if (res != 0) {
        return errno_tuple(ctx, err);
    }
    return OK_ATOM;
}

// littlefs:mkdir(Path) -> ok | {error, Reason}
static term nif_mkdir(Context *ctx, int argc, term argv[])
{
    UNUSED(argc);
    STRING_ARG(path, argv[0]);
    int res = mkdir(path, 0755);
    int err = errno;
    free(path);
    if (res != 0) {
        return errno_tuple(ctx, err);
    }
    return OK_ATOM;
}

struct DirEntry
{
    char *name;
    bool is_dir;
    size_t size;
};

static void free_entries(struct DirEntry *entries, size_t count)
{
    for (size_t i = 0; i < count; i++) {
        free(entries[i].name);
    }
    free(entries);
}

// littlefs:list_dir(Path) -> {ok, [{Name :: binary(), file | directory, Size}]} | {error, Reason}
static term nif_list_dir(Context *ctx, int argc, term argv[])
{
    UNUSED(argc);
    STRING_ARG(path, argv[0]);
    DIR *dir = opendir(path);
    if (IS_NULL_PTR(dir)) {
        int err = errno;
        free(path);
        return errno_tuple(ctx, err);
    }

    size_t plen = strlen(path);
    size_t count = 0, cap = 0;
    struct DirEntry *entries = NULL;
    int err = 0;
    struct dirent *de;
    while (!err && (de = readdir(dir)) != NULL) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) {
            continue;
        }
        if (count == cap) {
            cap = cap ? cap * 2 : 16;
            struct DirEntry *bigger = realloc(entries, cap * sizeof(struct DirEntry));
            if (IS_NULL_PTR(bigger)) {
                err = ENOMEM;
                break;
            }
            entries = bigger;
        }
        size_t nlen = strlen(de->d_name);
        char *full = malloc(plen + nlen + 2);
        char *name = malloc(nlen + 1);
        if (IS_NULL_PTR(full) || IS_NULL_PTR(name)) {
            free(full);
            free(name);
            err = ENOMEM;
            break;
        }
        memcpy(name, de->d_name, nlen + 1);
        memcpy(full, path, plen);
        full[plen] = '/';
        memcpy(full + plen + 1, de->d_name, nlen + 1);
        struct stat st;
        bool is_dir = de->d_type == DT_DIR;
        size_t size = 0;
        if (stat(full, &st) == 0) {
            is_dir = S_ISDIR(st.st_mode);
            size = is_dir ? 0 : (size_t) st.st_size;
        }
        free(full);
        entries[count].name = name;
        entries[count].is_dir = is_dir;
        entries[count].size = size;
        count++;
    }
    closedir(dir);
    free(path);
    if (err) {
        free_entries(entries, count);
        return errno_tuple(ctx, err);
    }

    size_t needed = TUPLE_SIZE(2);
    for (size_t i = 0; i < count; i++) {
        needed += CONS_SIZE + TUPLE_SIZE(3) + term_binary_heap_size(strlen(entries[i].name))
            + BOXED_INT64_SIZE;
    }
    if (UNLIKELY(memory_ensure_free(ctx, needed) != MEMORY_GC_OK)) {
        free_entries(entries, count);
        RAISE_ERROR(OUT_OF_MEMORY_ATOM);
    }
    term file_atom = make_atom(ctx->global, "file");
    term dir_atom = make_atom(ctx->global, "directory");
    term list = term_nil();
    for (size_t i = count; i > 0; i--) {
        struct DirEntry *e = &entries[i - 1];
        term t = term_alloc_tuple(3, &ctx->heap);
        term_put_tuple_element(t, 0,
            term_from_literal_binary(e->name, strlen(e->name), &ctx->heap, ctx->global));
        term_put_tuple_element(t, 1, e->is_dir ? dir_atom : file_atom);
        term_put_tuple_element(t, 2, term_make_maybe_boxed_int64((avm_int64_t) e->size, &ctx->heap));
        list = term_list_prepend(t, list, &ctx->heap);
    }
    free_entries(entries, count);
    term result = term_alloc_tuple(2, &ctx->heap);
    term_put_tuple_element(result, 0, OK_ATOM);
    term_put_tuple_element(result, 1, list);
    return result;
}

// ---------------------------------------------------------------------------------------------
// Registration

static void littlefs_nif_init(GlobalContext *global)
{
    ErlNifEnv env;
    erl_nif_env_partial_init_from_globalcontext(&env, global);
    mount_resource_type = enif_init_resource_type(
        &env, "littlefs_mount", &mount_resource_type_init, ERL_NIF_RT_CREATE, NULL);
}

#define DEFINE_NIF(fun)               \
    static const struct Nif fun##_def = { \
        .base.type = NIFFunctionType, \
        .nif_ptr = fun                \
    };

DEFINE_NIF(nif_mount)
DEFINE_NIF(nif_mount_ram)
DEFINE_NIF(nif_umount)
DEFINE_NIF(nif_format)
DEFINE_NIF(nif_info)
DEFINE_NIF(nif_read_file)
DEFINE_NIF(nif_write_file)
DEFINE_NIF(nif_delete)
DEFINE_NIF(nif_rename)
DEFINE_NIF(nif_list_dir)
DEFINE_NIF(nif_mkdir)

static const struct
{
    const char *name;
    const struct Nif *nif;
} nif_table[] = {
    { "littlefs:mount/2", &nif_mount_def },
    { "littlefs:mount_ram/2", &nif_mount_ram_def },
    { "littlefs:umount/1", &nif_umount_def },
    { "littlefs:format/1", &nif_format_def },
    { "littlefs:info/1", &nif_info_def },
    { "littlefs:read_file/1", &nif_read_file_def },
    { "littlefs:write_file/2", &nif_write_file_def },
    { "littlefs:delete/1", &nif_delete_def },
    { "littlefs:rename/2", &nif_rename_def },
    { "littlefs:list_dir/1", &nif_list_dir_def },
    { "littlefs:mkdir/1", &nif_mkdir_def },
};

static const struct Nif *littlefs_nif_get_nif(const char *nifname)
{
    if (strncmp(nifname, "littlefs:", 9) != 0) {
        return NULL;
    }
    for (size_t i = 0; i < sizeof(nif_table) / sizeof(nif_table[0]); i++) {
        if (!strcmp(nif_table[i].name, nifname)) {
            return nif_table[i].nif;
        }
    }
    return NULL;
}

REGISTER_NIF_COLLECTION(littlefs, littlefs_nif_init, NULL, littlefs_nif_get_nif)
