#include "denver_runtime.h"
#include "denver_sd.h"
#include "denver_board.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <reent.h>
#include <stddef.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

enum {
    FILE_COUNT = 4,
    FIRST_FILE = 3,
};

struct allocation {
    struct allocation *next;
    struct allocation *previous;
    size_t size;
    uint32_t padding;
};

struct file {
    int32_t position;
    int32_t length;
    bool active;
};

struct denver_posix_directory {
    struct denver_posix_directory *next;
    struct denver_directory stock;
    struct dirent entry;
};

static struct allocation *allocations;
static struct file files[FILE_COUNT];
static DIR *directories;
// Newlib saves and restores the processor status SPR. Lyra only needs a
// local unwind to its caller, so leave the stock firmware's status alone.
static intptr_t launcher_return[5];
static struct {
    const char *file;
    unsigned line;
} volatile lvgl_assertion;

_Static_assert(sizeof(struct allocation) == 16, "stock heap payload alignment");

const char *denver_sd_path(const char *path)
{
    static const char mount[] = "/sdcard";
    if (!path || strncmp(path, mount, sizeof(mount) - 1) != 0)
        return NULL;
    path += sizeof(mount) - 1;
    if (!*path)
        return "/";
    return *path == '/' ? path + 1 : NULL;
}

void *_malloc_r(struct _reent *reent, size_t size)
{
    if (!size)
        size = 1;
    if (size > UINT32_MAX - sizeof(struct allocation)) {
        reent->_errno = ENOMEM;
        return NULL;
    }
    struct allocation *entry = denver_alloc(size + sizeof(*entry), 32);
    if (!entry) {
        reent->_errno = ENOMEM;
        return NULL;
    }
    entry->size = size;
    entry->previous = NULL;
    entry->next = allocations;
    if (allocations)
        allocations->previous = entry;
    allocations = entry;
    return entry + 1;
}

void _free_r(struct _reent *reent, void *pointer)
{
    (void)reent;
    if (!pointer)
        return;
    struct allocation *entry = (struct allocation *)pointer - 1;
    if (entry->previous)
        entry->previous->next = entry->next;
    else
        allocations = entry->next;
    if (entry->next)
        entry->next->previous = entry->previous;
    denver_free(entry);
}

void *_calloc_r(struct _reent *reent, size_t count, size_t size)
{
    if (size && count > SIZE_MAX / size) {
        reent->_errno = ENOMEM;
        return NULL;
    }
    const size_t bytes = count * size;
    void *pointer = _malloc_r(reent, bytes);
    if (pointer)
        memset(pointer, 0, bytes);
    return pointer;
}

void *_realloc_r(struct _reent *reent, void *pointer, size_t size)
{
    if (!pointer)
        return _malloc_r(reent, size);
    if (!size) {
        _free_r(reent, pointer);
        return NULL;
    }
    const size_t original = ((struct allocation *)pointer - 1)->size;
    if (size <= original)
        return pointer;
    void *replacement = _malloc_r(reent, size);
    if (replacement) {
        memcpy(replacement, pointer, original);
        _free_r(reent, pointer);
    }
    return replacement;
}

void __malloc_lock(struct _reent *reent) { (void)reent; }
void __malloc_unlock(struct _reent *reent) { (void)reent; }
struct _reent *_or1k_libc_getreent(void) { return _impure_ptr; }

static int fail(int error)
{
    errno = error;
    return -1;
}

static struct file *lookup(int descriptor)
{
    const unsigned slot = (unsigned)descriptor - FIRST_FILE;
    return slot < FILE_COUNT && files[slot].active ? &files[slot] : NULL;
}

int _open(const char *path, int flags, ...)
{
    if ((flags & O_ACCMODE) != O_RDONLY || (flags & (O_CREAT | O_TRUNC | O_APPEND)))
        return fail(EROFS);
    const char *name = denver_sd_path(path);
    if (!name || !*name)
        return fail(ENOENT);
    const int slot = denver_sd_open(name);
    if (slot < 0)
        return fail(ENOENT);
    if (slot >= FILE_COUNT) {
        denver_sd_close(slot);
        return fail(ENOENT);
    }
    const int length = denver_sd_size(slot);
    if (length < 0) {
        denver_sd_close(slot);
        return fail(EIO);
    }
    files[slot] = (struct file){.length = length, .active = true};
    return slot + FIRST_FILE;
}

int _close(int descriptor)
{
    struct file *file = lookup(descriptor);
    if (!file)
        return fail(EBADF);
    file->active = false;
    return denver_sd_close(descriptor - FIRST_FILE) == 0 ? 0 : fail(EIO);
}

ssize_t _read(int descriptor, void *buffer, size_t bytes)
{
    struct file *file = lookup(descriptor);
    if (!file)
        return fail(EBADF);
    const size_t available = (size_t)(file->length - file->position);
    if (bytes > available)
        bytes = available;
    if (!bytes)
        return 0;
    const int count = denver_sd_read(descriptor - FIRST_FILE, buffer, bytes);
    if (count < 0 || (size_t)count > bytes)
        return fail(EIO);
    file->position += count;
    return count;
}

_off_t _lseek(int descriptor, _off_t offset, int whence)
{
    struct file *file = lookup(descriptor);
    if (!file)
        return fail(EBADF);
    int64_t position = offset;
    if (whence == SEEK_CUR)
        position += file->position;
    else if (whence == SEEK_END)
        position += file->length;
    else if (whence != SEEK_SET)
        return fail(EINVAL);
    if (position < 0 || position > file->length)
        return fail(EINVAL);
    const int result = denver_sd_seek(descriptor - FIRST_FILE, (int32_t)position);
    if (result != position)
        return fail(EIO);
    file->position = result;
    return result;
}

int _fstat(int descriptor, struct stat *status)
{
    struct file *file = lookup(descriptor);
    if (!file)
        return fail(EBADF);
    memset(status, 0, sizeof(*status));
    status->st_mode = S_IFREG | S_IRUSR;
    status->st_size = file->length;
    return 0;
}

int _stat(const char *path, struct stat *status)
{
    const char *name = denver_sd_path(path);
    if (!name)
        return fail(ENOENT);
    struct denver_directory directory;
    if (denver_directory_open(&directory, *name ? name : "/") == 0) {
        denver_directory_close(&directory);
        memset(status, 0, sizeof(*status));
        status->st_mode = S_IFDIR | S_IRUSR | S_IXUSR;
        return 0;
    }
    const int descriptor = _open(path, O_RDONLY);
    if (descriptor < 0)
        return -1;
    const int result = _fstat(descriptor, status);
    _close(descriptor);
    return result;
}

DIR *opendir(const char *path)
{
    const char *name = denver_sd_path(path);
    if (!name) {
        fail(ENOENT);
        return NULL;
    }
    DIR *directory = malloc(sizeof(*directory));
    if (!directory)
        return NULL;
    if (denver_directory_open(&directory->stock, *name ? name : "/") != 0) {
        free(directory);
        fail(ENOENT);
        return NULL;
    }
    directory->next = directories;
    directories = directory;
    return directory;
}

struct dirent *readdir(DIR *directory)
{
    struct denver_dir_entry file;
    const int result = denver_directory_next(&directory->stock, &file);
    if (result <= 0) {
        if (result < 0)
            fail(EIO);
        return NULL;
    }
    directory->entry.d_ino = 0;
    directory->entry.d_type = file.attributes & DENVER_SD_DIRECTORY ? DT_DIR : DT_REG;
    strcpy(directory->entry.d_name, file.name);
    return &directory->entry;
}

int closedir(DIR *directory)
{
    DIR **link = &directories;
    while (*link && *link != directory)
        link = &(*link)->next;
    if (!*link)
        return fail(EBADF);
    *link = directory->next;
    const int result = denver_directory_close(&directory->stock);
    free(directory);
    return result == 0 ? 0 : fail(EIO);
}

ssize_t _write(int descriptor, const void *buffer, size_t bytes)
{
    (void)buffer;
    return descriptor == 1 || descriptor == 2 ? (ssize_t)bytes : fail(EROFS);
}

int _isatty(int descriptor) { return descriptor >= 0 && descriptor <= 2; }

int mkdir(const char *path, mode_t mode)
{
    (void)path;
    (void)mode;
    return fail(EROFS);
}

int fsync(int descriptor)
{
    return fail(lookup(descriptor) ? EROFS : EBADF);
}

/* This Newlib build leaves the reentrant syscall entry points to the board. */
static int syscall_error(struct _reent *reent)
{
    reent->_errno = errno;
    return -1;
}

int _open_r(struct _reent *reent, const char *path, int flags, int mode)
{
    const int result = _open(path, flags, mode);
    return result < 0 ? syscall_error(reent) : result;
}

int _close_r(struct _reent *reent, int descriptor)
{
    return _close(descriptor) < 0 ? syscall_error(reent) : 0;
}

_ssize_t _read_r(struct _reent *reent, int descriptor, void *buffer, size_t bytes)
{
    const ssize_t result = _read(descriptor, buffer, bytes);
    return result < 0 ? syscall_error(reent) : result;
}

_ssize_t _write_r(struct _reent *reent, int descriptor, const void *buffer, size_t bytes)
{
    const ssize_t result = _write(descriptor, buffer, bytes);
    return result < 0 ? syscall_error(reent) : result;
}

_off_t _lseek_r(struct _reent *reent, int descriptor, _off_t offset, int whence)
{
    const _off_t result = _lseek(descriptor, offset, whence);
    return result < 0 ? syscall_error(reent) : result;
}

int _fstat_r(struct _reent *reent, int descriptor, struct stat *status)
{
    return _fstat(descriptor, status) < 0 ? syscall_error(reent) : 0;
}

int _stat_r(struct _reent *reent, const char *path, struct stat *status)
{
    return _stat(path, status) < 0 ? syscall_error(reent) : 0;
}

int _isatty_r(struct _reent *reent, int descriptor)
{
    if (_isatty(descriptor))
        return 1;
    reent->_errno = lookup(descriptor) ? ENOTTY : EBADF;
    return 0;
}

int _getpid_r(struct _reent *reent)
{
    (void)reent;
    return 1;
}

int _kill_r(struct _reent *reent, int pid, int signal)
{
    (void)pid;
    (void)signal;
    reent->_errno = ENOSYS;
    return -1;
}

static bool launcher_return_armed;

int denver_runtime_run(void (*application)(void))
{
    launcher_return_armed = true;
    if (__builtin_setjmp(launcher_return)) {
        launcher_return_armed = false;
        return -1;
    }
    application();
    launcher_return_armed = false;
    return 0;
}

void _exit(int code)
{
    (void)code;
    // Newlib abort/exit ends the loaded app, leaving the stock OS running.
    if (launcher_return_armed) {
        launcher_return_armed = false;
        __builtin_longjmp(launcher_return, 1);
    }
    for (;;) {}
}

void denver_lvgl_assert(const char *file, unsigned line)
{
    lvgl_assertion.file = file;
    lvgl_assertion.line = line;
    _exit(1);
}

void denver_lvgl_assert_info(const char **file, unsigned *line)
{
    if (file) *file = lvgl_assertion.file;
    if (line) *line = lvgl_assertion.line;
}

void denver_runtime_cleanup(void)
{
    while (directories)
        closedir(directories);
    for (unsigned slot = 0; slot < FILE_COUNT; ++slot)
        if (files[slot].active)
            _close(slot + FIRST_FILE);
    while (allocations) {
        struct allocation *entry = allocations;
        allocations = entry->next;
        denver_free(entry);
    }
}
