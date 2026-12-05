#ifndef OC_SEMA_SEMA_H
#define OC_SEMA_SEMA_H

#include "common/arena.h"
#include "common/common.h"
#include "common/diag.h"
#include "common/map.h"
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
    OC_UNSAFE_OP_PTR_CAST    = 1u << 4u,
    OC_UNSAFE_OP_UNION_READ  = 1u << 5u
};

typedef struct {
    OcUnsafeKind kind;
    const OcSourceFile *source;
    OcSpan span;
    OcStr enclosing_fn;
    OcStr detail;
    uint32_t op_flags;
} OcUnsafeEntry;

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

/* Consolidated semantic resolution record for an OcExpr (1 lookup per node) */
typedef struct {
    const OcType *type;
    const OcSymbol *sym;
    const OcMethodCall *method_call;
    const OcOpCall *op_call;
    const OcVtableInfo *dyn_vtable;
    /* Call, field & safety metadata recorded during type checking */
    const OcExpr *call_receiver; /* Non-NULL for instance method calls (handles `v.m` and `v.m[T]`) */
    const OcType *call_fn_type;  /* OC_TY_FN for all fn/method calls; NULL for enum variant ctor */
    OcSelfKind call_self_kind;
    bool call_eval_callee;       /* True when `callee` is a runtime expression (fn ptr / field) */
    bool is_struct_field;
    bool field_through_deref;
    const OcSymbol *catch_err_sym;
    uint32_t catch_scope_depth;
    uint64_t const_u64;
    OcStr const_str;
    bool has_const_u64;
    bool has_const_str;
    bool is_folded;              /* A compile-time constant; its value is `const_val` */
    OcConstVal const_val;
    bool coerce_array_slice;
    bool coerce_mut_slice;
    /* `@format(w, f, args)`: one checked `args.i.format(w)` call per element */
    const OcExpr *const *format_parts;
    size_t format_part_count;
} OcExprRes;

/* Consolidated semantic resolution record for an OcStmt */
typedef struct {
    const OcType *type;
    const OcSymbol *binding_sym;     /* let / var / with / if-let / while-let / for item */
    const OcSymbol *index_sym;       /* for i, x in ... index binding */
    const OcForIter *for_iter;
    const OcSymbol **match_arm_syms; /* match arm payload bindings (flat across arms) */
    size_t *match_arm_sym_offsets;   /* arm_count + 1 offsets into match_arm_syms */
    size_t match_arm_sym_total;
    uint32_t scope_depth;            /* scope depth of block/loop/with/defer/match-arm */
    bool has_comptime_if;
    bool comptime_if_taken;
    bool assert_diverges;
    bool match_exhaustive;
} OcStmtRes;

/* Consolidated semantic resolution record for an OcItem */
typedef struct {
    const OcType *type;
    const OcImplInfo *impl_owner;
} OcItemRes;

typedef struct {
    OcArena arena;
    const OcModule *module;
    OcTypeTable types;
    OcScope *root_scope;
    OcScope *module_scope;
    OcScope **module_scopes;
    size_t module_scope_count;

    /* Consolidated AST side-tables */
    OcPtrMap exprs;           /* const OcExpr * -> OcExprRes * */
    OcPtrMap stmts;           /* const OcStmt * -> OcStmtRes * */
    OcPtrMap items;           /* const OcItem * -> OcItemRes * */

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
    OcPtrMap derive_origins;  /* OcImplInfo generated by `@derive` -> what it was derived from */
    /* Modules compiled from text the compiler generates: the built-in prelude (enum Ordering,
     * interfaces Eq / Ord / Hash / Iterator and their primitive impls) and `@derive` impls */
    struct OcGenModule **gen_modules;
    size_t gen_module_count;
    size_t gen_module_cap;
    /* Error sets in declaration order; every variant has a program-wide code (1..count) */
    /* Tuple types, interned by element types (each is an anonymous struct) */
    OcType **tuple_types;
    size_t tuple_type_count;
    size_t tuple_type_cap;
    /* `match` arms on an `anyerror` subject: const OcPattern * -> the OcErrorSetInfo named */
    OcPtrMap pattern_error_sets;
    const OcErrorSetInfo **error_sets;
    size_t error_set_count;
    size_t error_set_cap;
    uint32_t error_code_count;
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

const OcExprRes *oc_sema_expr_res(const OcSemaResult *res, const OcExpr *expr);
const OcStmtRes *oc_sema_stmt_res(const OcSemaResult *res, const OcStmt *stmt);
const OcItemRes *oc_sema_item_res(const OcSemaResult *res, const OcItem *item);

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

/* `--dump-types`: every type and resolution sema recorded, in a stable text form (sema_dump.c) */
void oc_sema_dump_types(const OcProgram *prog, const OcSemaResult *res, OcStrBuf *out);

void oc_sema_format_unsafe_audit(const OcSemaResult *res, OcStrBuf *out);
void oc_sema_print_unsafe_audit(const OcSemaResult *res, FILE *stream);

#endif /* OC_SEMA_SEMA_H */
