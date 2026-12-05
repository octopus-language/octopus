#if !defined(_WIN32) && !defined(_XOPEN_SOURCE)
#define _XOPEN_SOURCE 700 /* realpath() under strict -std=c11 */
#endif

#include "common/fs.h"

#include <errno.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <wchar.h>
#else
#include <dirent.h>
#include <sys/stat.h>
#endif

/* Keep offsets strictly within uint32_t so OcSpan stays compact (8 bytes) */
#define OC_MAX_SOURCE_SIZE ((size_t)(UINT32_MAX - 1u))

#if defined(_WIN32)
/* The file's final path as the file system sees it: resolves case differences, junctions
 * and symbolic links, so every spelling of one file yields the same string. Uses the ANSI
 * code page, like `fopen`. Returns NULL if the file can't be opened or the path converted. */
static char *win_final_path(const char *path) {
    int wlen = MultiByteToWideChar(CP_ACP, 0, path, -1, NULL, 0);
    if (wlen <= 0) return NULL;
    wchar_t *wpath = (wchar_t *)malloc((size_t)wlen * sizeof(wchar_t));
    if (wpath == NULL) return NULL;
    MultiByteToWideChar(CP_ACP, 0, path, -1, wpath, wlen);
    HANDLE h = CreateFileW(wpath, 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                           OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
    free(wpath);
    if (h == INVALID_HANDLE_VALUE) return NULL;

    char *out = NULL;
    DWORD n = GetFinalPathNameByHandleW(h, NULL, 0, FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    wchar_t *wfinal = n > 0 ? (wchar_t *)malloc(((size_t)n + 1u) * sizeof(wchar_t)) : NULL;
    if (wfinal != NULL &&
        GetFinalPathNameByHandleW(h, wfinal, n + 1u, FILE_NAME_NORMALIZED | VOLUME_NAME_DOS) > 0) {
        /* Strip the `\\?\` prefix; `\\?\UNC\server\share` becomes `\\server\share` */
        const wchar_t *p = wfinal;
        bool unc = false;
        if (wcsncmp(p, L"\\\\?\\UNC\\", 8) == 0) {
            p += 8;
            unc = true;
        } else if (wcsncmp(p, L"\\\\?\\", 4) == 0) {
            p += 4;
        }
        int len = WideCharToMultiByte(CP_ACP, 0, p, -1, NULL, 0, NULL, NULL);
        if (len > 0) {
            out = (char *)malloc((size_t)len + (unc ? 2u : 0u));
            if (out != NULL) {
                char *dst = out;
                if (unc) {
                    *dst++ = '\\';
                    *dst++ = '\\';
                }
                WideCharToMultiByte(CP_ACP, 0, p, -1, dst, len, NULL, NULL);
            }
        }
    }
    free(wfinal);
    CloseHandle(h);
    return out;
}
#endif

char *oc_fs_canonical_path(const char *path) {
    if (path == NULL || path[0] == '\0') return NULL;
#if defined(_WIN32)
    char *final_path = win_final_path(path);
    if (final_path != NULL) return final_path;
    /* Fallback (e.g. a path the ANSI code page can't express): lexical full path */
    char *full = _fullpath(NULL, path, 0);
    if (full == NULL) return NULL;
    FILE *probe = fopen(full, "rb");
    if (probe == NULL) {
        free(full);
        return NULL;
    }
    fclose(probe);
    return full;
#else
    return realpath(path, NULL);
#endif
}

const char *oc_file_error_str(OcFileError err) {
    switch (err) {
        case OC_FILE_OK:
            return "ok";
        case OC_FILE_ERR_NOT_FOUND:
            return "file not found";
        case OC_FILE_ERR_IO:
            return "I/O error while reading file";
        case OC_FILE_ERR_TOO_LARGE:
            return "file exceeds maximum supported size";
        case OC_FILE_ERR_OOM:
            return "out of memory";
    }
    return "unknown file error";
}

static bool build_line_index(const char *content, uint32_t len,
                             uint32_t **out_offsets, uint32_t *out_count) {
    uint32_t count = 1;
    for (uint32_t i = 0; i < len; i++) {
        if (content[i] == '\n') {
            count++;
        }
    }

    uint32_t *offsets = (uint32_t *)malloc((size_t)count * sizeof(uint32_t));
    if (offsets == NULL) {
        return false;
    }

    uint32_t idx = 0;
    offsets[idx++] = 0;
    for (uint32_t i = 0; i < len; i++) {
        if (content[i] == '\n') {
            offsets[idx++] = i + 1u;
        }
    }

    *out_offsets = offsets;
    *out_count = count;
    return true;
}

static char *dup_cstr(const char *s) {
    size_t len = strlen(s);
    char *copy = (char *)malloc(len + 1u);
    if (copy == NULL) {
        return NULL;
    }
    memcpy(copy, s, len + 1u);
    return copy;
}

static OcSourceMemoryHook g_memory_hook = NULL;

void oc_source_set_memory_hook(OcSourceMemoryHook hook) {
    g_memory_hook = hook;
}

OcFileError oc_source_from_memory(const char *virtual_path, OcStr content, OcSourceFile *out_file) {
    OC_ASSERT(virtual_path != NULL);
    OC_ASSERT(out_file != NULL);

    if (g_memory_hook != NULL) {
        g_memory_hook(virtual_path, content);
    }

    memset(out_file, 0, sizeof(*out_file));

    if (content.len > OC_MAX_SOURCE_SIZE) {
        return OC_FILE_ERR_TOO_LARGE;
    }

    char *path_copy = dup_cstr(virtual_path);
    if (path_copy == NULL) {
        return OC_FILE_ERR_OOM;
    }

    char *buf = (char *)malloc(content.len + 1u);
    if (buf == NULL) {
        free(path_copy);
        return OC_FILE_ERR_OOM;
    }
    if (content.len > 0 && content.data != NULL) {
        memcpy(buf, content.data, content.len);
    }
    buf[content.len] = '\0';

    uint32_t *offsets = NULL;
    uint32_t line_count = 0;
    if (!build_line_index(buf, (uint32_t)content.len, &offsets, &line_count)) {
        free(buf);
        free(path_copy);
        return OC_FILE_ERR_OOM;
    }

    out_file->path = path_copy;
    out_file->content = buf;
    out_file->len = (uint32_t)content.len;
    out_file->line_offsets = offsets;
    out_file->line_count = line_count;
    return OC_FILE_OK;
}

OcFileError oc_source_load(const char *path, OcSourceFile *out_file) {
    OC_ASSERT(path != NULL);
    OC_ASSERT(out_file != NULL);

    memset(out_file, 0, sizeof(*out_file));

    FILE *f = fopen(path, "rb");
    if (f == NULL) {
        if (errno == ENOENT) {
            return OC_FILE_ERR_NOT_FOUND;
        }
        return OC_FILE_ERR_IO;
    }

    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return OC_FILE_ERR_IO;
    }

    long raw_size = ftell(f);
    if (raw_size < 0) {
        fclose(f);
        return OC_FILE_ERR_IO;
    }

    size_t size = (size_t)raw_size;
    if (size > OC_MAX_SOURCE_SIZE) {
        fclose(f);
        return OC_FILE_ERR_TOO_LARGE;
    }

    if (fseek(f, 0, SEEK_SET) != 0) {
        fclose(f);
        return OC_FILE_ERR_IO;
    }

    char *path_copy = dup_cstr(path);
    if (path_copy == NULL) {
        fclose(f);
        return OC_FILE_ERR_OOM;
    }

    char *buf = (char *)malloc(size + 1u);
    if (buf == NULL) {
        free(path_copy);
        fclose(f);
        return OC_FILE_ERR_OOM;
    }

    if (size > 0) {
        size_t nread = fread(buf, 1u, size, f);
        if (nread != size) {
            free(buf);
            free(path_copy);
            fclose(f);
            return OC_FILE_ERR_IO;
        }
    }
    fclose(f);
    buf[size] = '\0';

    uint32_t *offsets = NULL;
    uint32_t line_count = 0;
    if (!build_line_index(buf, (uint32_t)size, &offsets, &line_count)) {
        free(buf);
        free(path_copy);
        return OC_FILE_ERR_OOM;
    }

    out_file->path = path_copy;
    out_file->content = buf;
    out_file->len = (uint32_t)size;
    out_file->line_offsets = offsets;
    out_file->line_count = line_count;
    return OC_FILE_OK;
}

void oc_source_free(OcSourceFile *file) {
    if (file == NULL) {
        return;
    }
    free(file->path);
    free(file->content);
    free(file->line_offsets);
    memset(file, 0, sizeof(*file));
}

bool oc_fs_is_dir(const char *path) {
    if (path == NULL || path[0] == '\0') return false;
#if defined(_WIN32)
    DWORD attrs = GetFileAttributesA(path);
    return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0;
#else
    struct stat st;
    return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
#endif
}

typedef struct {
    char *name;
    bool is_dir;
} OcDirEntry;

static int dir_entry_cmp(const void *a, const void *b) {
    return strcmp(((const OcDirEntry *)a)->name, ((const OcDirEntry *)b)->name);
}

static bool dir_entries_push(OcDirEntry **items, size_t *count, size_t *cap,
                             const char *name, bool is_dir) {
    if (*count == *cap) {
        size_t nc = *cap == 0 ? 16u : *cap * 2u;
        OcDirEntry *grown = (OcDirEntry *)realloc(*items, nc * sizeof(OcDirEntry));
        if (grown == NULL) return false;
        *items = grown;
        *cap = nc;
    }
    char *copy = dup_cstr(name);
    if (copy == NULL) return false;
    (*items)[*count].name = copy;
    (*items)[*count].is_dir = is_dir;
    (*count)++;
    return true;
}

bool oc_fs_list_dir(const char *dir, OcFsDirVisitor visit, void *user) {
    OC_ASSERT(dir != NULL);
    OC_ASSERT(visit != NULL);
    OcDirEntry *items = NULL;
    size_t count = 0;
    size_t cap = 0;
    bool ok = true;

#if defined(_WIN32)
    size_t dl = strlen(dir);
    char *pattern = (char *)malloc(dl + 3u);
    if (pattern == NULL) return false;
    memcpy(pattern, dir, dl);
    size_t pl = dl;
    if (pl > 0 && pattern[pl - 1u] != '\\' && pattern[pl - 1u] != '/') pattern[pl++] = '\\';
    pattern[pl++] = '*';
    pattern[pl] = '\0';
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA(pattern, &fd);
    free(pattern);
    if (h == INVALID_HANDLE_VALUE) return false;
    do {
        if (strcmp(fd.cFileName, ".") == 0 || strcmp(fd.cFileName, "..") == 0) continue;
        bool is_dir = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        if (!dir_entries_push(&items, &count, &cap, fd.cFileName, is_dir)) {
            ok = false;
            break;
        }
    } while (FindNextFileA(h, &fd));
    FindClose(h);
#else
    DIR *d = opendir(dir);
    if (d == NULL) return false;
    size_t dl = strlen(dir);
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
        size_t nl = strlen(ent->d_name);
        char *full = (char *)malloc(dl + nl + 2u);
        if (full == NULL) {
            ok = false;
            break;
        }
        memcpy(full, dir, dl);
        full[dl] = '/';
        memcpy(full + dl + 1u, ent->d_name, nl + 1u);
        bool is_dir = oc_fs_is_dir(full);
        free(full);
        if (!dir_entries_push(&items, &count, &cap, ent->d_name, is_dir)) {
            ok = false;
            break;
        }
    }
    closedir(d);
#endif

    if (ok && count > 1u) qsort(items, count, sizeof(OcDirEntry), dir_entry_cmp);
    for (size_t i = 0; i < count; i++) {
        if (ok) visit(items[i].name, items[i].is_dir, user);
        free(items[i].name);
    }
    free(items);
    return ok;
}

OcStr oc_source_as_str(const OcSourceFile *file) {
    OC_ASSERT(file != NULL);
    return oc_str_from_parts(file->content, file->len);
}

OcLineCol oc_source_line_col(const OcSourceFile *file, uint32_t offset) {
    OC_ASSERT(file != NULL);
    OC_ASSERT(file->line_count > 0);

    if (offset > file->len) {
        offset = file->len;
    }

    /* Binary search for the largest line index with line_offsets[idx] <= offset */
    uint32_t lo = 0;
    uint32_t hi = file->line_count;
    while (lo + 1u < hi) {
        uint32_t mid = lo + (hi - lo) / 2u;
        if (file->line_offsets[mid] <= offset) {
            lo = mid;
        } else {
            hi = mid;
        }
    }

    return (OcLineCol){
        .line = lo + 1u,
        .col = (offset - file->line_offsets[lo]) + 1u
    };
}

OcStr oc_source_line_text(const OcSourceFile *file, uint32_t line_1based) {
    OC_ASSERT(file != NULL);
    if (line_1based == 0 || line_1based > file->line_count) {
        return (OcStr){ .data = "", .len = 0 };
    }

    uint32_t idx = line_1based - 1u;
    uint32_t start = file->line_offsets[idx];
    uint32_t end = (idx + 1u < file->line_count) ? file->line_offsets[idx + 1u] : file->len;

    if (end > start && file->content[end - 1u] == '\n') {
        end--;
    }
    if (end > start && file->content[end - 1u] == '\r') {
        end--;
    }

    return oc_str_from_parts(file->content + start, (size_t)(end - start));
}
