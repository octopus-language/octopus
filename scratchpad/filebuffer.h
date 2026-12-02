#ifndef FILEBUFFER_H
#define FILEBUFFER_H

#include <stdint.h>

typedef struct {
    char *data;
    size_t len;
    bool ok;
} FileBuffer;

FileBuffer read_file(const char *path);

#endif // FILEBUFFER_H