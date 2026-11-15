#include "lyra_sd.h"

#include <cerrno>
#include <cstring>

namespace lyra::sd {
namespace {
// All native Lyra filesystem calls run on the launcher thread. The stock
// decoder owns its own file handle and is pumped between GUI operations.
bool acquired;
}

bool init() { return true; }
bool audio_waiting() { return false; }

bool acquire(Client, TickType_t)
{
    if (acquired)
        return false;
    acquired = true;
    return true;
}

void release(Client) { acquired = false; }

size_t read(FILE *file, void *buffer, size_t size, Client)
{
    return std::fread(buffer, 1, size, file);
}

size_t write(FILE *, const void *, size_t, Client)
{
    errno = EROFS;
    return 0;
}

int seek(FILE *file, long offset, int origin, Client)
{
    return std::fseek(file, offset, origin);
}

FILE *open(const char *path, const char *mode, Client)
{
    if (!path || !mode) {
        errno = EINVAL;
        return nullptr;
    }
    if (mode[0] != 'r' || std::strchr(mode, '+')) {
        errno = EROFS;
        return nullptr;
    }
    return std::fopen(path, mode);
}

int close(FILE *file, Client) { return std::fclose(file); }

int remove(const char *, Client)
{
    errno = EROFS;
    return -1;
}

int rename(const char *, const char *, Client)
{
    errno = EROFS;
    return -1;
}

bool read_exact(FILE *file, void *buffer, size_t size, Client client, size_t chunk_size)
{
    auto *next = static_cast<unsigned char *>(buffer);
    if (!chunk_size)
        return size == 0;
    while (size) {
        const size_t length = size < chunk_size ? size : chunk_size;
        if (read(file, next, length, client) != length)
            return false;
        next += length;
        size -= length;
    }
    return true;
}

bool write_exact(FILE *file, const void *buffer, size_t size, Client client, size_t)
{
    return !size || write(file, buffer, size, client) == size;
}
}  // namespace lyra::sd
