#ifndef OC_SEMA_SEMA_H
#define OC_SEMA_SEMA_H

#include "common/arena.h"
#include "common/common.h"
#include "common/diag.h"
#include "common/str.h"
#include "frontend/ast.h"
#include "frontend/loader.h"
#include "frontend/token.h"
#include "sema/symtab.h"
#include "sema/type.h"

typedef enum {
    OC_UNSAFE_BLOCK = 0,
    OC_UNSAFE_EXTERN_FN,
    OC_UNSAFE_EXTERN_STRUCT
} OcUnsafeKind;

enum {
    OC_UNSAFE_OP_NONE        = 0u,
    OC_UNSAFE_OP_EXTERN_CALL = 1u << 0u,
    OC_UNSAFE_OP_RAW_DEREF   = 1u << 1u,
    OC_UNSAFE_OP_RAW_INDEX   = 1u << 2u,
    OC_UNSAFE_OP_PTR_ARITH   = 1u << 3u,
    OC_UNSAFE_OP_PTR_CAST    = 1u << 4u
};

typedef struct {
    OcUnsafeKind kind;
    const OcSourceFile *source;
    OcSpan span;
    OcStr enclosing_fn;
    OcStr detail;
    uint32_t op_flags;
} OcUnsafeEntry;

typedef struct OcPtrMapEntry OcPtrMapEntry;

typedef struct {
    OcPtrMapEntry **buckets;
    size_t bucket_count;
} OcPtrMap;

typedef struct {
    const OcItem *item;
    const OcStructInfo *owner_struct; /* NULL for free functions */
    const OcSourceFile *source;
    OcScope *mod_scope;
    OcStr mod_prefix;
    OcStr symbol_name;                /* Impl methods: the full symbol (else derived from the item) */
    const OcType *self_type;          /* Impl methods: the implementing type */
} OcInstFnEntry;

typedef struct OcGenModule {
    OcSourceFile source;
    OcTokenList tokens;
    OcModule module;
} OcGenModule;

/* `impl Iface for Type { ... }`: one per impl block, plus one per instance of a generic impl */
typedef struct OcImplInfo {
    const OcItem *item;           /* The impl block (a clone for generic-impl instances) */
    const OcItem *template_item;  /* The impl block as written */
    OcInterfaceInfo *iface;       /* Resolved interface (NULL for generic templates / on error) */
    const OcItem *iface_template; /* The interface's declaration as written */
    OcType *target;               /* Implementing type (NULL for generic templates / on error) */
    OcScope *scope;               /* `Self` and the impl's generic parameters */
    const OcSourceFile *def_source;
    OcScope *def_module_scope;
    OcStr module_prefix;
    OcStr symbol_base;            /* Method symbols are `<symbol_base>.<method>` */
    OcMethodInfo *methods;        /* In the interface's declaration (vtable) order */
    size_t method_count;
    const struct OcVtableInfo *vtable;
    bool is_generic;              /* An `impl[T]` template: instances are separate entries */
    bool is_builtin;              /* Part of the built-in prelude */
    bool resolved;                /* Header resolved (pass 2) */
    bool members_ready;
    bool bad;                     /* Rejected (orphan rule, overlap, bad signature) */
} OcImplInfo;

/* Dynamic-dispatch table for one (type, interface) pair: method symbols in vtable order */
typedef struct OcVtableInfo {
    OcStr label;
    OcStr *entries;
    size_t entry_count;
} OcVtableInfo;

typedef enum {
    OC_MCALL_STATIC = 0, /* A call to a known impl method */
    OC_MCALL_DYN         /* A call through a `*dyn` vtable */
} OcMethodCallKind;

/* How a method call, operator or `for` loop that goes through an interface is lowered */
typedef struct {
    OcMethodCallKind kind;
    OcStr symbol;            /* OC_MCALL_STATIC: the function to call */
    OcSelfKind self_kind;
    const OcType *fn_type;   /* Parameters without the receiver, and the return type */
    const OcType *self_type; /* Receiver value type (the interface type for dyn calls) */
    uint32_t vtable_index;   /* OC_MCALL_DYN */
} OcMethodCall;

/* `a == b` / `a < b` on a type with an `Eq` / `Ord` impl */
typedef struct {
    OcMethodCall call;       /* `eq` or `cmp` */
    bool is_cmp;             /* `cmp` returning `Ordering`; else `eq` returning bool */
    const OcType *ordering;  /* The `Ordering` enum type (is_cmp) */
} OcOpCall;

/* `for x in it` over an `Iterator[T]` */
typedef struct {
    OcMethodCall next;       /* `next(mut self) -> ?T` */
    const OcType *iter_type; /* Type of the iterable expression (`It` or `*mut It`) */
    const OcType *item_type; /* `?T` */
} OcForIter;

typedef struct {
    OcArena arena;
    const OcModule *module;
    OcTypeTable types;
    OcScope *root_scope;
    OcScope *module_scope;
    OcScope **module_scopes;
    size_t module_scope_count;

    OcPtrMap expr_types;
    OcPtrMap expr_symbols;
    OcPtrMap expr_consts;
    OcPtrMap expr_const_strs;
    OcPtrMap expr_folded;     /* Expressions folded to a constant value during checking */
    OcPtrMap item_types;
    OcPtrMap stmt_types;

    OcInstFnEntry *inst_fns;
    size_t inst_fn_count;
    size_t inst_fn_cap;

    OcUnsafeEntry *unsafe_entries;
    size_t unsafe_count;
    size_t unsafe_cap;

    /* Interfaces */
    OcImplInfo **impls;       /* Every impl block and generic-impl instance */
    size_t impl_count;
    size_t impl_cap;
    OcVtableInfo **vtables;   /* Vtables that dynamic dispatch needs, in creation order */
    size_t vtable_count;
    size_t vtable_cap;
    OcPtrMap impl_fn_owner;   /* Impl method item -> OcImplInfo */
    OcPtrMap method_calls;    /* Call expr -> OcMethodCall (impl / dyn method calls) */
    OcPtrMap op_calls;        /* Binary expr -> OcOpCall */
    OcPtrMap dyn_coercions;   /* Expr coerced from `*T` to `*dyn I` -> OcVtableInfo */
    OcPtrMap for_iters;       /* For stmt -> OcForIter */
    OcPtrMap derive_origins;  /* OcImplInfo generated by `@derive` -> what it was derived from */
    /* Modules compiled from text the compiler generates: the built-in prelude (enum Ordering,
     * interfaces Eq / Ord / Hash / Iterator and their primitive impls) and `@derive` impls */
    struct OcGenModule **gen_modules;
    size_t gen_module_count;
    size_t gen_module_cap;
    OcType *ty_ordering;
    OcInterfaceInfo *iface_eq;
    OcInterfaceInfo *iface_ord;
    OcInterfaceInfo *iface_hash;
    const OcItem *iface_iterator_item;

    bool ok;
} OcSemaResult;

/*
 * Performs semantic analysis, type checking, flow-sensitive narrowing, and
 * compile-time safety verification on `mod`.
 * Returns true if analysis completed with zero errors.
 */
bool oc_sema_analyze(const OcModule *mod, OcDiagEngine *diag, OcSemaResult *out_result);
bool oc_sema_analyze_program(const OcProgram *prog, OcDiagEngine *diag, OcSemaResult *out_result);
void oc_sema_result_destroy(OcSemaResult *res);

const OcType *oc_sema_expr_type(const OcSemaResult *res, const OcExpr *expr);
const OcSymbol *oc_sema_expr_symbol(const OcSemaResult *res, const OcExpr *expr);
const OcType *oc_sema_item_type(const OcSemaResult *res, const OcItem *item);
const OcType *oc_sema_stmt_type(const OcSemaResult *res, const OcStmt *stmt);
bool oc_sema_expr_const_u64(const OcSemaResult *res, const OcExpr *expr, uint64_t *out_val);
bool oc_sema_expr_const_str(const OcSemaResult *res, const OcExpr *expr, OcStr *out_val);
bool oc_sema_comptime_if_taken(const OcSemaResult *res, const OcStmt *stmt);
const OcMethodCall *oc_sema_method_call(const OcSemaResult *res, const OcExpr *call_expr);
const OcOpCall *oc_sema_op_call(const OcSemaResult *res, const OcExpr *bin_expr);
const OcVtableInfo *oc_sema_dyn_coercion(const OcSemaResult *res, const OcExpr *expr);
const OcForIter *oc_sema_for_iter(const OcSemaResult *res, const OcStmt *for_stmt);

void oc_sema_format_unsafe_audit(const OcSemaResult *res, OcStrBuf *out);
void oc_sema_print_unsafe_audit(const OcSemaResult *res, FILE *stream);

#endif /* OC_SEMA_SEMA_H */
