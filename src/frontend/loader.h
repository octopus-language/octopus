#ifndef OC_FRONTEND_LOADER_H
#define OC_FRONTEND_LOADER_H

#include "common/common.h"
#include "common/diag.h"
#include "common/fs.h"
#include "common/str.h"
#include "frontend/ast.h"
#include "frontend/token.h"

typedef struct {
    OcSourceFile *source;
    OcTokenList tokens;
    OcModule ast;

    char *norm_path;
    char *module_name;     /* e.g. "std.io" or "" for root */
    char *symbol_prefix;   /* e.g. "std__io__" or "" for root */

    /* Parallel to ast.items[]: index into OcProgram.modules for OC_ITEM_IMPORT items, else SIZE_MAX */
    size_t *item_import_mod;
    bool is_root;
} OcLoadedModule;

typedef struct {
    OcLoadedModule *modules; /* Topologically sorted: dependencies before dependents; root is last */
    size_t module_count;
    size_t module_cap;
    size_t root_index;
} OcProgram;

typedef struct {
    const char *const *search_paths;
    size_t search_path_count;
} OcLoadOptions;

/*
 * Loads `entry_path` and recursively lexes/parses all transitive `import`ed `.oct`
 * modules into a topologically sorted `OcProgram`.
 */
bool oc_program_load(const char *entry_path, const OcLoadOptions *opts,
                     OcDiagEngine *diag, OcProgram *out_prog);

void oc_program_destroy(OcProgram *prog);

/* Deterministic dump of the loaded module graph (topological order, names, paths, imports) */
void oc_program_dump(const OcProgram *prog, FILE *out);

/* Optional observer called with every program `oc_program_load` builds (even one with
 * errors). NULL (the default) turns it off. The test suite uses it to export the
 * programs it compiles. */
typedef void (*OcProgramLoadHook)(const OcProgram *prog);
void oc_program_set_load_hook(OcProgramLoadHook hook);

#endif /* OC_FRONTEND_LOADER_H */
