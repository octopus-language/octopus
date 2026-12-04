#ifndef OC_SEMA_SYMTAB_H
#define OC_SEMA_SYMTAB_H

#include "common/arena.h"
#include "common/common.h"
#include "common/diag.h"
#include "common/str.h"
#include "frontend/ast.h"
#include "sema/type.h"

typedef enum {
    OC_SYM_VAR = 0,
    OC_SYM_CONST,
    OC_SYM_FN,
    OC_SYM_TYPE,
    OC_SYM_IMPORT
} OcSymbolKind;

typedef enum {
    OC_CONST_NONE = 0,
    OC_CONST_INT,
    OC_CONST_BOOL,
    OC_CONST_STR
} OcConstKind;

typedef struct {
    OcConstKind kind;
    int64_t i64_val;
    uint64_t u64_val;
    bool is_negative;
    bool bool_val;
    OcStr str_val; /* Unquoted raw bytes (for OC_CONST_STR) */
} OcConstVal;

typedef struct OcGenericArgVal {
    bool is_const;
    OcType *type;
    OcConstVal const_val;
} OcGenericArgVal;

typedef struct OcSymbol {
    OcSymbolKind kind;
    OcStr name;
    OcSpan span;
    OcType *type;

    uint32_t local_id;      /* Dense index within enclosing function (UINT32_MAX if non-local) */
    uint32_t scope_depth;   /* Lexical nesting depth (0 = root, 1 = module, 2+ = fn/block) */

    bool is_mut;            /* true for `var`, `mut self`, `take self`, or `with` resource */
    bool is_scoped_resource;/* true for `with arena = ... { ... }` bindings */
    bool is_param;
    bool is_self;
    OcSelfKind self_kind;   /* Receiver kind for `self` symbols and generic method symbols */
    bool is_extern;
    bool is_export;         /* `export fn`: C ABI, unmangled symbol */
    bool is_pub;
    bool is_generic;        /* true for uninstantiated generic fn / struct / enum templates */
    bool is_resolving;      /* Cycle guard for type aliases and consts */
    bool is_resolved;

    OcConstVal const_val;
    struct OcScope *module_scope;     /* For OC_SYM_IMPORT: exported scope of imported module */
    const OcSourceFile *def_source;   /* Defining source file (for cross-module generic instantiation) */
    struct OcScope *def_module_scope; /* Defining module scope */
    OcStr module_prefix;              /* Mangling prefix for defining module symbols */
    const OcItem *item_decl;
    const OcStmt *stmt_decl;

    struct OcSymbol *next_in_scope;
    struct OcSymbol *next_in_bucket;
} OcSymbol;

typedef enum {
    OC_SCOPE_ROOT = 0,
    OC_SCOPE_MODULE,
    OC_SCOPE_FN,
    OC_SCOPE_BLOCK,
    OC_SCOPE_LOOP
} OcScopeKind;

typedef struct OcScope {
    OcScopeKind kind;
    uint32_t depth;
    OcArena *arena;
    struct OcScope *parent;
    OcSymbol *head;
    OcSymbol **buckets;
    size_t bucket_count; /* Always power of two */
    size_t count;
} OcScope;

OcScope *oc_scope_new(OcArena *arena, OcScope *parent, OcScopeKind kind);

/* Inserts a symbol into `scope`. Returns false if a symbol with the same name already exists in `scope`. */
bool oc_scope_insert(OcScope *scope, OcSymbol *sym);

OcSymbol *oc_scope_lookup_local(const OcScope *scope, OcStr name);
OcSymbol *oc_scope_lookup(const OcScope *scope, OcStr name);

/* Edit-distance typo suggestions (Damerau-Levenshtein). Returns empty OcStr if no good match. */
size_t oc_edit_distance(OcStr a, OcStr b);
OcStr oc_find_closest_name(OcStr query, const OcStr *candidates, size_t count);

/* Finds the closest visible symbol name in the lexical scope chain.
 * If `require_type` is true, only considers OC_SYM_TYPE; if false, considers value symbols. */
OcStr oc_scope_find_closest(const OcScope *scope, OcStr query, bool require_type);

#endif /* OC_SEMA_SYMTAB_H */
