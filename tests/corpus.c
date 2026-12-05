/* Corpus export: with OC_CORPUS_DIR set, every program the test suite compiles is written
 * out as plain `.oct` files, so the same inputs can be fed to another compiler build and
 * the outputs compared.
 *
 *   <dir>/prog-<hash>/<name>.oct    a program loaded with oc_program_load: its entry file,
 *                                   under its original file name
 *   <dir>/prog-<hash>/<a>/<b>.oct   its own imported modules (std is left out: use -I <repo>)
 *   <dir>/frag-<hash>/main.oct      a source created in memory (single module; may be a
 *                                   fragment that only lexes or parses)
 *   <dir>/<kind>-<hash>/origin.txt  "test: <test name>" and "entry: <entry file name>"
 *
 * Directories are named by a hash of their content, so a program compiled by several tests
 * (or at several optimization levels) is written once. */

#if !defined(_WIN32) && !defined(_XOPEN_SOURCE)
#define _XOPEN_SOURCE 700 /* mkdir() under strict -std=c11 */
#endif

#include "corpus.h"

#include "common/fs.h"
#include "common/str.h"
#include "frontend/loader.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#include <direct.h>
#else
#include <sys/stat.h>
#endif

static const char *g_dir = NULL;
static const OcTestCtx *g_ctx = NULL;

static void make_dir(const char *path) {
#if defined(_WIN32)
    (void)_mkdir(path);
#else
    (void)mkdir(path, 0777);
#endif
}

/* Creates every directory on the way to the file `path` */
static void make_parent_dirs(const char *path) {
    size_t n = strlen(path);
    char *tmp = (char *)malloc(n + 1u);
    if (tmp == NULL) return;
    memcpy(tmp, path, n + 1u);
    for (size_t i = 1; i < n; i++) {
        if (tmp[i] == '/' || tmp[i] == '\\') {
            char saved = tmp[i];
            tmp[i] = '\0';
            make_dir(tmp);
            tmp[i] = saved;
        }
    }
    free(tmp);
}

static bool path_exists(const char *path) {
    FILE *fp = fopen(path, "rb");
    if (fp == NULL) return false;
    fclose(fp);
    return true;
}

static void write_file(const char *path, const char *data, size_t len) {
    make_parent_dirs(path);
    FILE *fp = fopen(path, "wb");
    if (fp == NULL) return;
    if (len > 0) (void)fwrite(data, 1u, len, fp);
    fclose(fp);
}

/* FNV-1a, 64-bit */
static uint64_t hash_bytes(uint64_t h, const char *data, size_t len) {
    for (size_t i = 0; i < len; i++) {
        h ^= (unsigned char)data[i];
        h *= 1099511628211ull;
    }
    return h;
}

static const uint64_t HASH_SEED = 14695981039346656037ull;

static bool is_std_module(const char *name) {
    return strcmp(name, "std") == 0 || strncmp(name, "std.", 4u) == 0;
}

static void write_origin(const char *case_dir, const char *entry) {
    OcStrBuf p;
    oc_strbuf_init(&p);
    oc_strbuf_push_fmt(&p, "%s/origin.txt", case_dir);
    const char *name = (g_ctx != NULL && g_ctx->current_test != NULL) ? g_ctx->current_test : "?";
    OcStrBuf text;
    oc_strbuf_init(&text);
    oc_strbuf_push_fmt(&text, "test: %s\nentry: %s\n", name, entry);
    write_file(oc_strbuf_cstr(&p), text.data, text.len);
    oc_strbuf_free(&text);
    oc_strbuf_free(&p);
}

/* The last path segment of `path` */
static const char *base_name(const char *path) {
    const char *base = path;
    for (const char *c = path; *c != '\0'; c++) {
        if (*c == '/' || *c == '\\') base = c + 1;
    }
    return base;
}

static void on_program(const OcProgram *prog) {
    if (prog->module_count == 0 || prog->modules[prog->root_index].source == NULL) return;
    const char *entry = base_name(prog->modules[prog->root_index].source->path);

    uint64_t h = HASH_SEED;
    for (size_t i = 0; i < prog->module_count; i++) {
        const OcLoadedModule *m = &prog->modules[i];
        if (m->source == NULL || (!m->is_root && is_std_module(m->module_name))) continue;
        const char *name = m->is_root ? entry : m->module_name;
        h = hash_bytes(h, name, strlen(name) + 1u);
        h = hash_bytes(h, m->source->content, m->source->len);
    }

    OcStrBuf dir, path;
    oc_strbuf_init(&dir);
    oc_strbuf_init(&path);
    oc_strbuf_push_fmt(&dir, "%s/prog-%016llx", g_dir, (unsigned long long)h);
    oc_strbuf_push_fmt(&path, "%s/origin.txt", oc_strbuf_cstr(&dir));
    if (!path_exists(oc_strbuf_cstr(&path))) {
        for (size_t i = 0; i < prog->module_count; i++) {
            const OcLoadedModule *m = &prog->modules[i];
            if (m->source == NULL || (!m->is_root && is_std_module(m->module_name))) continue;
            oc_strbuf_clear(&path);
            oc_strbuf_push_fmt(&path, "%s/", oc_strbuf_cstr(&dir));
            if (m->is_root) {
                oc_strbuf_push_cstr(&path, entry);
            } else {
                for (const char *c = m->module_name; *c != '\0'; c++) {
                    oc_strbuf_push_char(&path, *c == '.' ? '/' : *c);
                }
                oc_strbuf_push_cstr(&path, ".oct");
            }
            write_file(oc_strbuf_cstr(&path), m->source->content, m->source->len);
        }
        write_origin(oc_strbuf_cstr(&dir), entry);
    }
    oc_strbuf_free(&path);
    oc_strbuf_free(&dir);
}

static void on_memory_source(const char *virtual_path, OcStr content) {
    (void)virtual_path;
    uint64_t h = hash_bytes(HASH_SEED, content.data, content.len);
    OcStrBuf dir, path;
    oc_strbuf_init(&dir);
    oc_strbuf_init(&path);
    oc_strbuf_push_fmt(&dir, "%s/frag-%016llx", g_dir, (unsigned long long)h);
    oc_strbuf_push_fmt(&path, "%s/origin.txt", oc_strbuf_cstr(&dir));
    if (!path_exists(oc_strbuf_cstr(&path))) {
        oc_strbuf_clear(&path);
        oc_strbuf_push_fmt(&path, "%s/main.oct", oc_strbuf_cstr(&dir));
        write_file(oc_strbuf_cstr(&path), content.data, content.len);
        write_origin(oc_strbuf_cstr(&dir), "main.oct");
    }
    oc_strbuf_free(&path);
    oc_strbuf_free(&dir);
}

void oc_corpus_init(const OcTestCtx *ctx) {
    const char *dir = getenv("OC_CORPUS_DIR");
    if (dir == NULL || dir[0] == '\0') return;
    g_dir = dir;
    g_ctx = ctx;
    make_dir(dir);
    oc_program_set_load_hook(on_program);
    oc_source_set_memory_hook(on_memory_source);
}
