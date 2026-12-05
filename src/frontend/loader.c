#include "frontend/loader.h"
#include "common/map.h"
#include "frontend/lexer.h"
#include "frontend/parser.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static bool file_exists(const char *path) {
    FILE *fp = fopen(path, "rb");
    if (fp == NULL) return false;
    fclose(fp);
    return true;
}

static char *dup_cstr(const char *s) {
    size_t n = strlen(s);
    char *copy = (char *)malloc(n + 1u);
    OC_ASSERT(copy != NULL);
    memcpy(copy, s, n + 1u);
    return copy;
}

/* Lexically normalizes a path: forward slashes, lowercase on Windows, `.` segments
 * dropped and `dir/..` pairs collapsed. Any number of segments is supported. */
static char *normalize_path_lexical(const char *path) {
    size_t n = strlen(path);
    char *tmp = (char *)malloc(n + 1u);
    OC_ASSERT(tmp != NULL);
    for (size_t i = 0; i <= n; i++) {
        char c = path[i];
        if (c == '\\') c = '/';
#if defined(_WIN32)
        c = (char)tolower((unsigned char)c);
#endif
        tmp[i] = c;
    }

    /* Segment starts and lengths; a path of n bytes has at most n/2 + 1 segments */
    size_t seg_cap = n / 2u + 1u;
    size_t *seg_starts = (size_t *)malloc(seg_cap * sizeof(size_t));
    size_t *seg_lens = (size_t *)malloc(seg_cap * sizeof(size_t));
    OC_ASSERT(seg_starts != NULL && seg_lens != NULL);
    size_t seg_count = 0;

    size_t p = 0;
    bool leading_slash = (tmp[0] == '/');
    while (p < n) {
        while (p < n && tmp[p] == '/') p++;
        if (p >= n) break;
        size_t start = p;
        while (p < n && tmp[p] != '/') p++;
        size_t slen = p - start;
        if (slen == 1u && tmp[start] == '.') {
            continue;
        }
        bool is_dotdot = (slen == 2u && tmp[start] == '.' && tmp[start + 1u] == '.');
        if (is_dotdot && seg_count > 0 &&
            !(seg_lens[seg_count - 1u] == 2u && tmp[seg_starts[seg_count - 1u]] == '.' &&
              tmp[seg_starts[seg_count - 1u] + 1u] == '.')) {
            seg_count--;
            continue;
        }
        OC_ASSERT(seg_count < seg_cap);
        seg_starts[seg_count] = start;
        seg_lens[seg_count] = slen;
        seg_count++;
    }

    OcStrBuf out;
    oc_strbuf_init(&out);
    if (leading_slash) oc_strbuf_push_char(&out, '/');
    for (size_t i = 0; i < seg_count; i++) {
        if (i > 0) oc_strbuf_push_char(&out, '/');
        oc_strbuf_push_str(&out, oc_str_from_parts(tmp + seg_starts[i], seg_lens[i]));
    }
    char *res = dup_cstr(oc_strbuf_cstr(&out));
    oc_strbuf_free(&out);
    free(seg_starts);
    free(seg_lens);
    free(tmp);
    return res;
}

/* Module identity key: the canonical absolute path when the file exists, so that the
 * same file reached through a relative path, an absolute `-I` path, or `..` hops is
 * loaded exactly once. Falls back to the lexical form for unresolvable paths. */
static char *normalize_path(const char *path) {
    char *canon = oc_fs_canonical_path(path);
    char *res = normalize_path_lexical(canon != NULL ? canon : path);
    free(canon);
    return res;
}

static void dir_of_path(const char *path, OcStrBuf *out_dir) {
    oc_strbuf_clear(out_dir);
    size_t n = strlen(path);
    size_t last_sep = SIZE_MAX;
    for (size_t i = 0; i < n; i++) {
        if (path[i] == '/' || path[i] == '\\') {
            last_sep = i;
        }
    }
    if (last_sep != SIZE_MAX) {
        oc_strbuf_push_str(out_dir, oc_str_from_parts(path, last_sep));
    }
}

static bool try_candidate(const char *base_dir, const OcIdent *segs, size_t seg_count,
                          OcStrBuf *out_path) {
    /* Try `<base>/<seg0>/<seg1>.oct`, then `<base>/<seg0>/<seg1>/mod.oct` */
    for (int mode = 0; mode < 2; mode++) {
        oc_strbuf_clear(out_path);
        if (base_dir != NULL && base_dir[0] != '\0') {
            oc_strbuf_push_cstr(out_path, base_dir);
            oc_strbuf_push_char(out_path, '/');
        }
        for (size_t i = 0; i < seg_count; i++) {
            if (i > 0) oc_strbuf_push_char(out_path, '/');
            oc_strbuf_push_str(out_path, segs[i].name);
        }
        if (mode == 0) {
            oc_strbuf_push_cstr(out_path, ".oct");
        } else {
            oc_strbuf_push_cstr(out_path, "/mod.oct");
        }
        if (file_exists(oc_strbuf_cstr(out_path))) {
            return true;
        }
    }
    return false;
}

static bool resolve_import_path(const char *importer_path, const char *root_dir,
                                const OcLoadOptions *opts,
                                const OcIdent *segs, size_t seg_count,
                                OcStrBuf *out_path) {
    OcStrBuf imp_dir;
    oc_strbuf_init(&imp_dir);
    dir_of_path(importer_path, &imp_dir);

    /* 1. Relative to importing file's directory */
    if (try_candidate(oc_strbuf_cstr(&imp_dir), segs, seg_count, out_path)) {
        oc_strbuf_free(&imp_dir);
        return true;
    }

    /* 2. Explicit search paths (-I) */
    if (opts != NULL) {
        for (size_t i = 0; i < opts->search_path_count; i++) {
            if (try_candidate(opts->search_paths[i], segs, seg_count, out_path)) {
                oc_strbuf_free(&imp_dir);
                return true;
            }
        }
    }

    /* 3. Relative to current working directory (handles `import std.io` from repo root) */
    if (try_candidate("", segs, seg_count, out_path)) {
        oc_strbuf_free(&imp_dir);
        return true;
    }

    /* 4. Relative to root file's directory and parent directory (handles `examples/foo.oct` -> `../std/io.oct`) */
    if (root_dir != NULL && root_dir[0] != '\0') {
        if (try_candidate(root_dir, segs, seg_count, out_path)) {
            oc_strbuf_free(&imp_dir);
            return true;
        }
        OcStrBuf parent;
        oc_strbuf_init(&parent);
        oc_strbuf_push_fmt(&parent, "%s/..", root_dir);
        bool found = try_candidate(oc_strbuf_cstr(&parent), segs, seg_count, out_path);
        oc_strbuf_free(&parent);
        if (found) {
            oc_strbuf_free(&imp_dir);
            return true;
        }
    }

    /* 5. Relative to importer's parent (e.g. inside `std/fmt.oct` importing `std.vec`) */
    if (imp_dir.len > 0) {
        OcStrBuf parent;
        oc_strbuf_init(&parent);
        oc_strbuf_push_fmt(&parent, "%s/..", oc_strbuf_cstr(&imp_dir));
        bool found = try_candidate(oc_strbuf_cstr(&parent), segs, seg_count, out_path);
        oc_strbuf_free(&parent);
        if (found) {
            oc_strbuf_free(&imp_dir);
            return true;
        }
    }

    oc_strbuf_free(&imp_dir);
    return false;
}

/* Internal DFS loader state */
typedef struct {
    OcLoadedModule mod;
    uint8_t state; /* 0 = unseen, 1 = visiting (cycle!), 2 = done */
    size_t final_index;
} LoaderNode;

typedef struct {
    const OcLoadOptions *opts;
    OcDiagEngine *diag;
    const char *root_dir;

    LoaderNode *nodes;
    size_t node_count;
    size_t node_cap;
    OcHashIndex path_index;

    size_t *topo_order;
    size_t topo_count;
    size_t topo_cap;

    bool had_error;
} LoaderCtx;

static size_t find_node_by_norm(const LoaderCtx *lc, const char *norm_path) {
    if (lc->path_index.cap == 0u) return SIZE_MAX;
    uint64_t h = oc_hash_bytes(norm_path, strlen(norm_path));
    size_t mask = lc->path_index.cap - 1u;
    for (size_t pos = (size_t)(h & (uint64_t)mask); ; pos = (pos + 1u) & mask) {
        OcHashIndexSlot sl = lc->path_index.slots[pos];
        if (sl.index_plus_1 == 0u) break;
        if (sl.hash == h && strcmp(lc->nodes[sl.index_plus_1 - 1u].mod.norm_path, norm_path) == 0) {
            return sl.index_plus_1 - 1u;
        }
    }
    return SIZE_MAX;
}

/* `fn main(args: []str)` or `fn main() -> ... ! E`: the program entry calls into std.os */
static bool root_main_needs_os(const OcModule *ast) {
    for (size_t i = 0; i < ast->item_count; i++) {
        const OcItem *it = ast->items[i];
        if (it->kind != OC_ITEM_FN || !oc_str_eq_cstr(it->as.fn_decl.name.name, "main")) continue;
        const OcTypeNode *rt = it->as.fn_decl.ret_type;
        return it->as.fn_decl.param_count > 0u || (rt != NULL && rt->kind == OC_TYPE_ERROR_UNION);
    }
    return false;
}

static size_t load_module_dfs(LoaderCtx *lc, const char *file_path,
                              const char *mod_name, const char *sym_prefix,
                              bool is_root, const OcSourceFile *importer_src, OcSpan import_span) {
    char *norm = normalize_path(file_path);
    size_t existing = find_node_by_norm(lc, norm);
    if (existing != SIZE_MAX) {
        free(norm);
        if (lc->nodes[existing].state == 1u) {
            oc_diag_report(lc->diag, OC_DIAG_ERROR, importer_src, import_span,
                           "circular import detected involving module '%s'",
                           lc->nodes[existing].mod.module_name[0] != '\0'
                               ? lc->nodes[existing].mod.module_name
                               : file_path);
            lc->had_error = true;
        }
        return existing;
    }

    if (lc->node_count >= lc->node_cap) {
        size_t nc = lc->node_cap == 0 ? 16u : lc->node_cap * 2u;
        lc->nodes = (LoaderNode *)realloc(lc->nodes, nc * sizeof(LoaderNode));
        OC_ASSERT(lc->nodes != NULL);
        lc->node_cap = nc;
    }

    size_t nid = lc->node_count++;
    memset(&lc->nodes[nid], 0, sizeof(LoaderNode));
    lc->nodes[nid].state = 1u;
    lc->nodes[nid].mod.source = (OcSourceFile *)calloc(1u, sizeof(OcSourceFile));
    OC_ASSERT(lc->nodes[nid].mod.source != NULL);
    lc->nodes[nid].mod.norm_path = norm;
    oc_hash_index_insert(&lc->path_index, oc_hash_bytes(norm, strlen(norm)), nid);
    lc->nodes[nid].mod.module_name = dup_cstr(mod_name);
    lc->nodes[nid].mod.symbol_prefix = dup_cstr(sym_prefix);
    lc->nodes[nid].mod.is_root = is_root;

    OcFileError ferr = oc_source_load(file_path, lc->nodes[nid].mod.source);
    if (ferr != OC_FILE_OK) {
        oc_diag_report(lc->diag, OC_DIAG_ERROR, importer_src, import_span,
                       "could not open '%s': %s", file_path, oc_file_error_str(ferr));
        lc->had_error = true;
        lc->nodes[nid].state = 2u;
        goto finish_node;
    }

    oc_token_list_init(&lc->nodes[nid].mod.tokens);
    if (!oc_lexer_tokenize_parallel(lc->nodes[nid].mod.source, lc->diag,
                                    &lc->nodes[nid].mod.tokens, 0u)) {
        lc->had_error = true;
        lc->nodes[nid].state = 2u;
        goto finish_node;
    }

    if (!oc_parse_module(lc->nodes[nid].mod.source, &lc->nodes[nid].mod.tokens,
                         lc->diag, &lc->nodes[nid].mod.ast)) {
        lc->had_error = true;
    }

    size_t item_count = lc->nodes[nid].mod.ast.item_count;
    if (item_count > 0) {
        lc->nodes[nid].mod.item_import_mod = (size_t *)malloc(item_count * sizeof(size_t));
        OC_ASSERT(lc->nodes[nid].mod.item_import_mod != NULL);
        for (size_t i = 0; i < item_count; i++) {
            lc->nodes[nid].mod.item_import_mod[i] = SIZE_MAX;
        }
    }

    /* Recursively load all imports */
    for (size_t i = 0; i < item_count; i++) {
        const OcItem *it = lc->nodes[nid].mod.ast.items[i];
        if (it->kind != OC_ITEM_IMPORT) continue;

        OcStrBuf resolved_path, mname, prefix;
        oc_strbuf_init(&resolved_path);
        oc_strbuf_init(&mname);
        oc_strbuf_init(&prefix);

        for (size_t s = 0; s < it->as.import_decl.path_count; s++) {
            if (s > 0) {
                oc_strbuf_push_char(&mname, '.');
                oc_strbuf_push_cstr(&prefix, "__");
            }
            oc_strbuf_push_str(&mname, it->as.import_decl.path[s].name);
            oc_strbuf_push_str(&prefix, it->as.import_decl.path[s].name);
        }
        oc_strbuf_push_cstr(&prefix, "__");

        /* Snapshot importer path/source before recursive call may realloc lc->nodes! */
        const OcSourceFile *cur_src = lc->nodes[nid].mod.source;
        char *cur_path = dup_cstr(cur_src->path);
        if (!resolve_import_path(cur_path, lc->root_dir, lc->opts,
                                 it->as.import_decl.path, it->as.import_decl.path_count,
                                 &resolved_path)) {
            oc_diag_report(lc->diag, OC_DIAG_ERROR, cur_src, it->span,
                           "could not resolve import '%s'", oc_strbuf_cstr(&mname));
            lc->had_error = true;
        } else {
            size_t dep_nid = load_module_dfs(lc, oc_strbuf_cstr(&resolved_path),
                                             oc_strbuf_cstr(&mname), oc_strbuf_cstr(&prefix),
                                             false, cur_src, it->span);
            lc->nodes[nid].mod.item_import_mod[i] = dep_nid;
        }

        free(cur_path);
        oc_strbuf_free(&resolved_path);
        oc_strbuf_free(&mname);
        oc_strbuf_free(&prefix);
    }

    /* The entry needs std.os when `main` takes `args` or returns an error union */
    if (is_root && root_main_needs_os(&lc->nodes[nid].mod.ast)) {
        OcIdent segs[2] = { { OC_STR_LIT("std"), oc_span_make(0, 0) },
                            { OC_STR_LIT("os"), oc_span_make(0, 0) } };
        OcStrBuf resolved_path;
        oc_strbuf_init(&resolved_path);
        const OcSourceFile *cur_src = lc->nodes[nid].mod.source;
        char *cur_path = dup_cstr(cur_src->path);
        if (resolve_import_path(cur_path, lc->root_dir, lc->opts, segs, 2u, &resolved_path)) {
            (void)load_module_dfs(lc, oc_strbuf_cstr(&resolved_path), "std.os", "std__os__",
                                  false, cur_src, oc_span_make(0, 0));
        }
        free(cur_path);
        oc_strbuf_free(&resolved_path);
    }

finish_node:
    lc->nodes[nid].state = 2u;
    if (lc->topo_count >= lc->topo_cap) {
        size_t nc = lc->topo_cap == 0 ? 16u : lc->topo_cap * 2u;
        lc->topo_order = (size_t *)realloc(lc->topo_order, nc * sizeof(size_t));
        OC_ASSERT(lc->topo_order != NULL);
        lc->topo_cap = nc;
    }
    lc->nodes[nid].final_index = lc->topo_count;
    lc->topo_order[lc->topo_count++] = nid;
    return nid;
}

static OcProgramLoadHook g_load_hook = NULL;

void oc_program_set_load_hook(OcProgramLoadHook hook) {
    g_load_hook = hook;
}

bool oc_program_load(const char *entry_path, const OcLoadOptions *opts,
                     OcDiagEngine *diag, OcProgram *out_prog) {
    OC_ASSERT(entry_path != NULL && out_prog != NULL);
    memset(out_prog, 0, sizeof(*out_prog));

    OcStrBuf rdir;
    oc_strbuf_init(&rdir);
    dir_of_path(entry_path, &rdir);

    LoaderCtx lc;
    memset(&lc, 0, sizeof(lc));
    lc.opts = opts;
    lc.diag = diag;
    lc.root_dir = oc_strbuf_cstr(&rdir);

    size_t root_nid = load_module_dfs(&lc, entry_path, "", "", true, NULL, oc_span_make(0, 0));

    /* Move loaded modules into topologically sorted out_prog->modules[] */
    out_prog->module_count = lc.topo_count;
    out_prog->module_cap = lc.topo_count;
    if (lc.topo_count > 0) {
        out_prog->modules = (OcLoadedModule *)calloc(lc.topo_count, sizeof(OcLoadedModule));
        OC_ASSERT(out_prog->modules != NULL);
        for (size_t i = 0; i < lc.topo_count; i++) {
            size_t nid = lc.topo_order[i];
            out_prog->modules[i] = lc.nodes[nid].mod;
            /* Remap item_import_mod from node IDs to topological final_index */
            size_t ic = out_prog->modules[i].ast.item_count;
            for (size_t k = 0; k < ic; k++) {
                size_t dep_nid = out_prog->modules[i].item_import_mod[k];
                if (dep_nid != SIZE_MAX && dep_nid < lc.node_count) {
                    out_prog->modules[i].item_import_mod[k] = lc.nodes[dep_nid].final_index;
                }
            }
            if (nid == root_nid) {
                out_prog->root_index = i;
            }
        }
    }

    oc_hash_index_free(&lc.path_index);
    free(lc.nodes);
    free(lc.topo_order);
    oc_strbuf_free(&rdir);
    if (g_load_hook != NULL) {
        g_load_hook(out_prog);
    }
    return !lc.had_error && !oc_diag_has_errors(diag);
}

void oc_program_destroy(OcProgram *prog) {
    if (prog == NULL) return;
    for (size_t i = 0; i < prog->module_count; i++) {
        OcLoadedModule *m = &prog->modules[i];
        oc_module_destroy(&m->ast);
        oc_token_list_free(&m->tokens);
        if (m->source != NULL) {
            oc_source_free(m->source);
            free(m->source);
        }
        free(m->norm_path);
        free(m->module_name);
        free(m->symbol_prefix);
        free(m->item_import_mod);
    }
    free(prog->modules);
    memset(prog, 0, sizeof(*prog));
}

void oc_program_dump(const OcProgram *prog, FILE *out) {
    if (prog == NULL || out == NULL) return;
    fprintf(out, "Program(modules=%zu, root=%zu)\n", prog->module_count, prog->root_index);
    for (size_t i = 0; i < prog->module_count; i++) {
        const OcLoadedModule *m = &prog->modules[i];
        fprintf(out, "  [%zu] %s name=\"%s\" prefix=\"%s\" items=%zu path=\"%s\"\n",
                i,
                m->is_root ? "root" : "module",
                m->module_name != NULL ? m->module_name : "",
                m->symbol_prefix != NULL ? m->symbol_prefix : "",
                m->ast.item_count,
                m->norm_path != NULL ? m->norm_path : "");
        for (size_t k = 0; k < m->ast.item_count; k++) {
            const OcItem *it = m->ast.items[k];
            if (it == NULL || it->kind != OC_ITEM_IMPORT) continue;
            if (m->item_import_mod != NULL && m->item_import_mod[k] != SIZE_MAX) {
                fprintf(out, "    import[%zu] -> %zu\n", k, m->item_import_mod[k]);
            } else {
                fprintf(out, "    import[%zu] -> unresolved\n", k);
            }
        }
    }
}
