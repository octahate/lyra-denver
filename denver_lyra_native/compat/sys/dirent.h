#ifndef DENVER_SYS_DIRENT_H
#define DENVER_SYS_DIRENT_H

#include <sys/types.h>

typedef struct denver_posix_directory DIR;
struct dirent {
    ino_t d_ino;
    unsigned char d_type;
    char d_name[256];
};

#define DT_UNKNOWN 0
#define DT_DIR 4
#define DT_REG 8

#endif
