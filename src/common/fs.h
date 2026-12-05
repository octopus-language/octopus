#ifndef OC_COMMON_FS_H
#define OC_COMMON_FS_H

#include "common/common.h"
#include "common/str.h"

typedef enum {
    OC_FILE_OK = 0,
    OC_FILE_ERR_NOT_FOUND,
    OC_FILE_ERR_IO,
    OC_FILE_ERR_TOO_LARGE,
    OC_FILE_ERR_OOM
} OcFileError;

typedef struct {
    uint32_t line; /* 1-based */
    uint32_t col;  /* 1-based byte column */
} OcLineCol;

typedef struct {
    char *path;
    char *content;
    uint32_t len;
    uint32_t *line_offsets; /* Byte offset of start of each 1-based line */
    uint32_t line_count;
} OcSourceFile;

const char *oc_file_error_str(OcFileError err);

OcFileError oc_source_load(const char *path, OcSourceFile *out_file);
OcFileError oc_source_from_memory(const char *virtual_path, OcStr content, OcSourceFile *out_file);

/* Optional observer called with every source `oc_source_from_memory` creates. NULL (the
 * default) turns it off. The test suite uses it to export the programs it compiles. */
typedef void (*OcSourceMemoryHook)(const char *virtual_path, OcStr content);
void oc_source_set_memory_hook(OcSourceMemoryHook hook);
void oc_source_free(OcSourceFile *file);

/* Resolves `path` to an absolute, canonical path naming the same file (symlinks and
 * `.`/`..` resolved where the platform allows). Returns a malloc'd string the caller
 * frees, or NULL if the path cannot be resolved (e.g. the file does not exist). */
char *oc_fs_canonical_path(const char *path);

/* True if `path` names an existing directory. */
bool oc_fs_is_dir(const char *path);

/* Calls `visit` once for each entry of the directory `dir` (never `.` or `..`), in
 * byte-wise name order. Returns false if the directory cannot be read. */
typedef void (*OcFsDirVisitor)(const char *name, bool is_dir, void *user);
bool oc_fs_list_dir(const char *dir, OcFsDirVisitor visit, void *user);

OcStr oc_source_as_str(const OcSourceFile *file);
OcLineCol oc_source_line_col(const OcSourceFile *file, uint32_t offset);
OcStr oc_source_line_text(const OcSourceFile *file, uint32_t line_1based);

#endif /* OC_COMMON_FS_H */
