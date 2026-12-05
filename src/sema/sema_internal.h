#ifndef OC_SEMA_INTERNAL_H
#define OC_SEMA_INTERNAL_H

#include "sema/sema.h"

typedef enum {
    OC_INIT_UNINIT = 0,
    OC_INIT_MAYBE,
    OC_INIT_INIT
} OcInitState;

typedef enum {
    OC_MOVE_NONE = 0,
    OC_MOVE_MAYBE,
    OC_MOVE_MOVED
} OcMoveState;

/* A loan: a value may hold a reference into (or derived from) local `root_id`. Loan lists
 * are immutable and arena-allocated, so flow states can be copied by value. */
typedef struct OcLoan {
    uint32_t root_id;
    bool is_mut;
    /* true: may point into the root's own storage (`&x`, `arr[..]`, a `mut self` receiver).
     * false: only into memory the root owns or refers to (result of a by-value `self` call),
     * which still blocks mutation of the root but survives the root's own copy dying. */
    bool is_storage;
    /* true: a reborrow through pointer local `root_id` (a value read from a `*T`, `[]T` or
     * `*dyn I` local, or from a `self` receiver). It does not point into the pointer local itself,
     * so escape checks ignore it; it marks the holder as derived from that pointer, so mutating
     * through the pointer (a `mut self` call, a `*mut` argument) conflicts with it. `field`
     * is the first field read through the pointer, when known. */
    bool is_deref;
    /* A reborrow that may point into memory the pointer's target owns (`p.as_slice()` of a
     * `*mut Vec`), which mutating through the pointer can free. Otherwise it is a copy of the
     * pointer or points into the target's own storage, which stays valid. */
    bool is_owned;
    bool has_field;
    OcStr field;
    OcSpan span;
    const struct OcLoan *next;
} OcLoan;

typedef struct {
    bool is_local;
    uint32_t scope_depth;
    const OcSymbol *local;
    OcStr field_name;
    bool has_field;
    /* Every local this value may borrow from, including through calls, struct fields
     * and other values (in addition to the direct `local` root above) */
    const OcLoan *loans;
    /* May point into a function-lifetime temporary: an array rvalue or a constant viewed as a
     * slice. Valid anywhere in the function, but must not be returned or stored through a
     * pointer. `temp_span` is where the temporary was created. */
    bool is_temp;
    OcSpan temp_span;
} OcRefOrigin;

typedef struct {
    OcInitState init;
    OcMoveState moved;
    OcSpan move_span;
    bool known_null;
    bool may_hold_resource;
    bool defer_consumed;
    uint32_t defer_scope_depth;
    OcSpan defer_span;
    bool errdefer_consumed;
    uint32_t errdefer_scope_depth;
    OcSpan errdefer_span;

    OcType *narrowed_type;
    OcRefOrigin origin;

    bool holds_borrow;
    bool borrow_is_mut;
    uint32_t borrow_target_id;
    OcStr borrow_field;
    bool borrow_has_field;
    OcSpan borrow_span;
} OcLocalFlow;

typedef struct {
    OcMoveState moved;
    OcSpan move_span;
    bool defer_consumed;
    uint32_t defer_scope_depth;
    OcSpan defer_span;
    bool errdefer_consumed;
    uint32_t errdefer_scope_depth;
    OcSpan errdefer_span;
} OcSelfFieldFlow;

typedef struct {
    OcLocalFlow *vars;
    size_t count;
    size_t cap;
    OcSelfFieldFlow *self_fields;
    size_t self_field_count;
    bool terminated;
    bool warned_unreachable;
} OcFlowState;

typedef struct {
    OcType *type;
    bool is_lvalue;
    bool is_mut_lvalue;
    const OcSymbol *sym;
    const OcSymbol *lvalue_root;
    OcStr lvalue_field;
    bool has_lvalue_field;
    bool lvalue_through_deref;
    OcRefOrigin origin;
    OcConstVal const_val;
    bool is_const;
} OcExprInfo;

typedef struct {
    uint32_t local_id;
    OcType *narrowed_type;
    bool known_null;
} OcNarrowFact;

typedef struct {
    OcNarrowFact *items;
    size_t count;
    size_t cap;
} OcNarrowList;

/* Collects the values that an `if` / `match` / block / `loop` used as a value produces:
 * the final expression of each branch, or each `break value` of a `loop` */
typedef struct OcYield {
    OcType *expected;     /* Type the context asks for (a hint; may be NULL) */
    bool force_expected;  /* Every value must convert to `expected` (`catch` blocks) */
    const char *what;     /* "'if' expression", "block", ... for diagnostics */
    uint32_t scope_depth; /* Scope the construct is in: values must not borrow from deeper ones */
    const OcExpr **exprs;
    OcExprInfo *infos;
    size_t count;
    size_t cap;
} OcYield;

typedef struct {
    OcType **narrowed; /* Per-local narrowed type during Pass A (NULL if unnarrowed) */
    size_t count;
    size_t cap;
    bool terminated;
    bool warned_unreachable;
} OcNarrowState;

typedef struct {
    bool has_break;
    OcNarrowState break_narrow;
    OcStr label;
    bool is_loop;
    OcYield *yield;
} OcTypeLoopTrack;

typedef struct {
    bool has_break;
    OcFlowState break_flow;
    bool has_continue;
    OcFlowState continue_flow;
    uint32_t scope_depth; /* Loop body scope depth (locals >= this belong to the loop) */
    OcStr label;          /* Loop label, empty if none */
    bool is_loop;         /* A `loop` (the only kind that can produce a value) */
    void *safety_yield;   /* Safety-pass yield collector when `loop` is used as a value */
} OcLoopTrack;

#define OC_MAX_GENERIC_DEPTH 64u

typedef struct {
    const OcSourceFile *source;
    OcSpan span;
    const char *desc;
} OcInstStackFrame;

typedef struct {
    OcInstStackFrame frames[OC_MAX_GENERIC_DEPTH];
    size_t count;
} OcInstStack;

typedef struct {
    const OcItem *template_item;
    const OcStructInfo *owner_struct; /* Non-NULL for generic methods */
    OcGenericArgVal *args;
    size_t arg_count;
    OcItem *cloned_item;
    OcType *type;
    OcSymbol *sym;
    OcImplInfo *impl;                 /* Generic-impl instances */
} OcGenericInstEntry;

typedef struct {
    OcGenericInstEntry *entries;
    size_t count;
    size_t cap;
    OcHashIndex index;
} OcGenericCache;

typedef struct OcImplListNode {
    OcImplInfo *impl;
    struct OcImplListNode *next;
} OcImplListNode;

typedef struct {
    OcImplListNode *head;
    OcImplListNode *tail;
} OcImplList;

/* Program-wide semantic analysis environment (one per oc_sema_analyze* run) */
typedef struct {
    const OcProgram *prog;
    OcDiagEngine *diag;
    OcSemaResult *res;

    /* Function items whose bodies are checked (or being checked): comptime evaluation
     * needs a callee's expression types, so it may check a body ahead of pass 3 */
    OcPtrMap body_state;

    /* O(1) deduplication for res->inst_fns[] */
    OcPtrMap inst_fn_seen;

    /* O(1) impl lookup tables */
    OcHashIndex concrete_impl_index;    /* (target, iface_template) -> index in res->impls[] */
    OcPtrMap impls_by_target;           /* OcType* target -> OcImplListNode* (concrete impls) */
    OcPtrMap generic_impls_by_iface;    /* const OcItem* iface_template -> OcImplListNode* */
    OcImplInfo **generic_impls;         /* Compact list of all resolved generic impl templates */
    size_t generic_impl_count;
    size_t generic_impl_cap;

    /* Shared generic instantiation cache & active instantiation call stack */
    OcGenericCache generic_cache;
    OcInstStack inst_stack;

    bool had_error;
} OcSemaEnv;

/* Module-scoped view (switched cleanly when entering a module, generic def, or impl) */
typedef struct {
    const OcModule *ast;
    const OcSourceFile *source;
    size_t index;
    OcStr prefix;
    OcScope *scope;
    bool comptime_consts_ready; /* Pass 2 reached constants whose value needs comptime calls */
} OcModCtx;

/* Per-function body checking state (fresh instance per checked function) */
typedef struct {
    OcStr name;
    OcType *ret_type;
    OcStructInfo *owner_struct;
    OcSymbol *self_sym;
    bool is_deinit;
    bool in_fn;
    uint32_t scope_depth;

    /* Per-function local symbol table (indexed by local_id) */
    OcSymbol **locals;
    size_t local_count;
    size_t local_cap;

    /* Pass A (typecheck + narrowing) state */
    OcNarrowState narrow;
    OcTypeLoopTrack *type_loops;
    size_t type_loop_count;
    size_t type_loop_cap;

    /* Pass B (post-typecheck safety: init, moves, borrows, escape) state */
    OcFlowState flow;
    uint32_t loop_depth;
    uint32_t defer_depth;
    uint32_t unsafe_depth;
    size_t active_unsafe_entry_idx;
    bool has_active_unsafe_entry;

    OcLoopTrack *loop_stack;
    size_t loop_stack_count;
    size_t loop_stack_cap;

    /* The left side of the plain `=` being checked: writing a union field is safe */
    const OcExpr *union_write_target;
} OcFnCtx;

/* Active semantic checker context passed through sema routines */
typedef struct {
    OcSemaEnv *env;        /* Shared program-wide environment */
    OcModCtx mod;          /* Current module view */
    OcFnCtx fn;            /* Active function / constant-eval state */
    OcScope *scope;        /* Active lexical scope */

    bool allow_iface_type; /* Resolving a bound / `impl` header: an interface is expected */
    bool sig_allows_self;  /* Resolving an interface or impl method signature */
    OcType *call_expected; /* Expected type of the call being checked (return-type inference) */
} OcSemaCtx;

typedef enum {
    OC_EXIT_SCOPE = 0,
    OC_EXIT_RETURN,
    OC_EXIT_BREAK,
    OC_EXIT_CONTINUE,
    OC_EXIT_TRY
} OcExitKind;

typedef struct {
    uint32_t root_id;
    bool has_field;
    OcStr field;
    bool is_mut;
    OcSpan span;
    OcStr root_name;
} OcCallArgBorrow;

typedef struct {
    OcCallArgBorrow *items;
    size_t count;
    size_t cap;
} OcCallBorrowList;

static inline const OcExpr *oc_sema_unwrap_group(const OcExpr *e) {
    while (e != NULL && e->kind == OC_EXPR_GROUP) {
        e = e->as.group.inner;
    }
    return e;
}

static inline size_t oc_sema_find_struct_field_idx(const OcStructInfo *si, OcStr name) {
    if (si == NULL) return SIZE_MAX;
    for (size_t i = 0; i < si->field_count; i++) {
        if (oc_str_eq(si->fields[i].name, name)) return i;
    }
    return SIZE_MAX;
}

/* Context lifecycle & core symbol helpers (sema.c) */
void oc_sema_env_init(OcSemaEnv *env, const OcProgram *prog, OcDiagEngine *diag, OcSemaResult *res);
void oc_sema_env_destroy(OcSemaEnv *env);
void oc_fn_ctx_init(OcFnCtx *fn);
void oc_fn_ctx_free(OcFnCtx *fn);
OcSemaCtx oc_sema_ctx_make(OcSemaEnv *env, OcModCtx mod, OcScope *scope);
void oc_sema_ctx_destroy(OcSemaCtx *ctx);
OcExprRes *oc_sema_expr_res_mut(OcSemaResult *res, const OcExpr *expr);
OcStmtRes *oc_sema_stmt_res_mut(OcSemaResult *res, const OcStmt *stmt);
OcItemRes *oc_sema_item_res_mut(OcSemaResult *res, const OcItem *item);
OcSymbol *oc_sema_alloc_symbol(OcSemaCtx *ctx, OcSymbolKind kind, OcStr name, OcSpan span);
uint32_t oc_sema_register_local(OcSemaCtx *ctx, OcSymbol *sym, OcInitState init);
/* Type-checks `fn_item`'s body now if pass 3 has not reached it yet. Returns false when the
 * body is still being checked further up the stack (a cyclic comptime dependency). */
bool oc_sema_ensure_fn_body_checked(OcSemaCtx *ctx, const OcItem *fn_item, OcType *fn_type,
                                    OcStructInfo *owner_struct);
bool oc_sema_ensure_fn_body_checked_in_scope(OcSemaCtx *ctx, const OcItem *fn_item, OcType *fn_type,
                                             OcStructInfo *owner_struct, OcScope *fn_parent_scope);
/* Resolves a top-level constant on first use (forward references, dependency order) */
void oc_sema_resolve_const_sym(OcSemaCtx *ctx, OcSymbol *sym);

/* Diagnostics, type compatibility & unsafe audit (sema_diag.c) */
void oc_sema_error(OcSemaCtx *ctx, OcSpan span, const char *fmt, ...);
void oc_sema_warning(OcSemaCtx *ctx, OcSpan span, const char *fmt, ...);
void oc_sema_note(OcSemaCtx *ctx, OcSpan span, const char *fmt, ...);
size_t oc_sema_add_unsafe_entry(OcSemaCtx *ctx, OcUnsafeKind kind, OcSpan span,
                                OcStr enclosing_fn, OcStr detail);
void oc_sema_record_unsafe_op(OcSemaCtx *ctx, uint32_t op_flag, OcSpan span, const char *desc);
/* Coercion / assignability check. Returns true if `src` can be used where `dst` is expected. */
bool oc_sema_is_assignable(const OcType *dst, const OcType *src);
/* Reports a smart type-mismatch diagnostic with cast / unwrap / mutability hints. */
void oc_sema_report_type_mismatch(OcSemaCtx *ctx, OcSpan span, const char *context,
                                  const OcType *expected, const OcType *actual);
void oc_sema_report_operator_not_defined(OcSemaCtx *ctx, OcSpan span, const char *op,
                                         const OcType *ty);
void oc_sema_report_unknown_struct_field(OcSemaCtx *ctx, OcSpan span,
                                         const OcStructInfo *si, OcStr name);
void oc_sema_report_unknown_struct_method(OcSemaCtx *ctx, OcSpan span,
                                          const OcStructInfo *si, OcStr name);
void oc_sema_report_unknown_enum_variant(OcSemaCtx *ctx, OcSpan span,
                                         const OcEnumInfo *ei, OcStr name);
void oc_sema_report_unknown_error_variant(OcSemaCtx *ctx, OcSpan span,
                                          const OcErrorSetInfo *esi, OcStr name);

/* Type resolution & nominal member population (sema_types.c) */
OcType *oc_sema_resolve_type(OcSemaCtx *ctx, const OcTypeNode *node);
OcType *oc_sema_resolve_type_alias_sym(OcSemaCtx *ctx, OcSymbol *sym);
void oc_sema_check_struct_attrs(OcSemaCtx *ctx, const OcItem *item, OcStructInfo *info);
OcType *oc_sema_resolve_fn_signature(OcSemaCtx *ctx, const OcItem *fn_item,
                                     OcStructInfo *owner_struct,
                                     OcSelfKind *out_self_kind);
/* Struct field defaults (`name: T = value`): checked once the struct's members exist */
void oc_sema_check_field_defaults(OcSemaCtx *ctx, const OcItem *item, OcStructInfo *info);
void oc_sema_populate_struct_members(OcSemaCtx *ctx, const OcItem *item, OcStructInfo *info);
void oc_sema_populate_enum_variants(OcSemaCtx *ctx, const OcItem *item, OcEnumInfo *info);

/* Generics instantiation, inference & mangling (generics.c) */
void oc_generic_cache_free(OcGenericCache *cache);
void oc_sema_validate_generic_params(OcSemaCtx *ctx, const OcItem *item,
                                     const OcGenericParam *params, size_t count);
OcType *oc_sema_resolve_expr_as_type(OcSemaCtx *ctx, const OcExpr *expr);
OcType *oc_sema_instantiate_type(OcSemaCtx *ctx, OcSymbol *tmpl_sym,
                                 const OcGenericArg *args, size_t arg_count, OcSpan use_span);
OcSymbol *oc_sema_instantiate_fn_explicit(OcSemaCtx *ctx, OcSymbol *tmpl_sym,
                                          const OcGenericArg *args, size_t arg_count,
                                          OcSpan use_span);
OcSymbol *oc_sema_instantiate_fn_inferred(OcSemaCtx *ctx, OcSymbol *tmpl_sym,
                                          const OcExpr *call_expr, OcExprInfo *out_arg_infos,
                                          bool *out_arg_checked);
OcSymbol *oc_sema_instantiate_method_explicit(OcSemaCtx *ctx, const OcStructInfo *si,
                                              const OcMethodInfo *m,
                                              const OcGenericArg *args, size_t arg_count,
                                              OcSpan use_span);
OcSymbol *oc_sema_instantiate_method_inferred(OcSemaCtx *ctx, const OcStructInfo *si,
                                              const OcMethodInfo *m,
                                              const OcExpr *call_expr, OcExprInfo *out_arg_infos,
                                              bool *out_arg_checked);
void oc_sema_ensure_inst_method_checked(OcSemaCtx *ctx, const OcStructInfo *si,
                                        const OcMethodInfo *m, OcSpan use_span);
void oc_sema_record_inst_fn(OcSemaCtx *ctx, const OcItem *item, const OcStructInfo *owner_struct,
                            const OcSourceFile *source, OcScope *mod_scope, OcStr mod_prefix);

/* Generics helpers shared with interfaces.c (generics.c) */
OcGenericInstEntry *oc_generic_cache_find(OcGenericCache *cache, const OcItem *tmpl,
                                          const OcStructInfo *owner_struct,
                                          const OcGenericArgVal *args, size_t arg_count);
OcGenericInstEntry *oc_generic_cache_insert(OcGenericCache *cache, OcArena *arena,
                                            const OcItem *tmpl, const OcStructInfo *owner_struct,
                                            const OcGenericArgVal *args, size_t arg_count);
bool oc_sema_inst_stack_push(OcSemaCtx *ctx, OcSpan use_span, const char *desc);
void oc_sema_inst_stack_pop(OcSemaCtx *ctx);
OcScope *oc_sema_build_inst_scope(OcSemaCtx *ctx, OcScope *parent_scope,
                                  const OcGenericParam *params, const OcGenericArgVal *vals,
                                  size_t count);
/* Matches type pattern `pat` (mentioning `params`) against `actual`; true when every
 * parameter got bound. `vals` receives the bindings. */
bool oc_sema_unify_type_pattern(OcSemaCtx *ctx, const OcTypeNode *pat, OcType *actual,
                                const OcGenericParam *params, size_t param_count,
                                OcScope *def_scope, OcGenericArgVal *vals);
void oc_sema_mangle_type(const OcType *t, OcStrBuf *out);
OcStr oc_sema_make_display_name(OcArena *arena, OcStr base, const OcGenericArgVal *args, size_t count);
OcStr oc_sema_make_mangled_name(OcArena *arena, OcStr base, const OcGenericArgVal *args, size_t count);

/* Interfaces, impls, bounds & dynamic dispatch (interfaces.c) */
void oc_sema_prelude_text(OcStrBuf *out);
/* Lexes and parses generated source; the result lives as long as the sema result */
OcGenModule *oc_sema_compile_generated(OcSemaCtx *ctx, const char *virtual_path, const OcStrBuf *text);
void oc_sema_insert_top_symbol(OcSemaCtx *ctx, OcSymbol *sym);
void oc_sema_collect_interface(OcSemaCtx *ctx, const OcItem *item);
void oc_sema_collect_impl(OcSemaCtx *ctx, const OcItem *item);
/* Pass 1: `@derive(Eq, Ord, Hash)` on a struct / enum adds generated impls to the module */
void oc_sema_collect_derives(OcSemaCtx *ctx, const OcItem *item);
/* Pass 2: interface signatures, impl headers & members, bounds of generic items */
void oc_sema_resolve_interfaces(OcSemaCtx *ctx);
/* Resolves and indexes the module's impl headers (target and interface), so that bounds on
 * struct fields and signatures can find them; idempotent */
void oc_sema_resolve_impl_headers(OcSemaCtx *ctx);
/* The headers (if not done yet), then every impl's members against its interface */
void oc_sema_resolve_impls(OcSemaCtx *ctx);
/* Pass 3: impl method bodies */
void oc_sema_check_impl_bodies(OcSemaCtx *ctx);
/* Builds the info of a generic interface instance (called by oc_sema_instantiate_type) */
OcType *oc_sema_new_interface_type(OcSemaCtx *ctx, const OcItem *item, const OcItem *template_item,
                                   OcStr name, OcStr base_name, OcStr mangled_name, OcStr prefix,
                                   bool is_pub, const OcSourceFile *def_source, OcScope *def_scope,
                                   OcScope *type_scope, const OcGenericArgVal *args, size_t arg_count);
/* Resolves a type node that must name an interface (bounds, impl headers, `dyn`) */
OcInterfaceInfo *oc_sema_resolve_iface_ref(OcSemaCtx *ctx, const OcTypeNode *node);
/* Checks object safety and resolves the methods as seen through `*dyn` */
bool oc_sema_iface_dyn_ready(OcSemaCtx *ctx, OcInterfaceInfo *iface, OcSpan use_span);
OcImplInfo *oc_sema_find_impl(OcSemaCtx *ctx, OcType *ty, const OcInterfaceInfo *iface);
/* Finds the impl of any instance of the interface declared by `iface_template` */
OcImplInfo *oc_sema_find_impl_of(OcSemaCtx *ctx, OcType *ty, const OcItem *iface_template);
/* Finds the impl method `name` of `ty`. Reports an ambiguity (two interfaces) at `span`. */
bool oc_sema_find_impl_method(OcSemaCtx *ctx, OcType *ty, OcStr name, OcSpan span,
                              OcImplInfo **out_impl, const OcMethodInfo **out_method);
/* Checks the body of an impl method on first use and queues it for lowering */
void oc_sema_use_impl_method(OcSemaCtx *ctx, OcImplInfo *impl, const OcMethodInfo *m, OcSpan use_span);
void oc_sema_fill_method_call(OcSemaCtx *ctx, OcMethodCall *mc, OcImplInfo *impl, const OcMethodInfo *m);
const OcVtableInfo *oc_sema_impl_vtable(OcSemaCtx *ctx, OcImplInfo *impl, OcSpan use_span);
/* Checks the interface bounds of `params` against `vals` (bounds resolved in `inst_scope`).
 * Reports failures at `use_span` in the current source. */
bool oc_sema_check_bounds(OcSemaCtx *ctx, const OcGenericParam *params, size_t count,
                          const OcGenericArgVal *vals, OcScope *inst_scope,
                          const OcSourceFile *def_source, OcSpan use_span);
/* `*T` / `*mut T` (or `*dyn` weakening) to `*dyn I`: checks and records the vtable */
bool oc_sema_check_dyn_coerce(OcSemaCtx *ctx, const OcExpr *expr, OcExprInfo *info,
                              OcType *expected, const char *context);
bool oc_sema_impl_visible(const OcSemaCtx *ctx, const OcImplInfo *impl);

/* Literals, coercion & constant initializers (sema_const.c) */
bool oc_parse_int_literal(OcStr lex, uint64_t *out_val);
bool oc_parse_char_literal(OcStr lex, uint32_t *out_codepoint);
OcType *oc_sema_default_type(OcSemaCtx *ctx, OcType *t);
OcType *oc_sema_unwrap_expected_for_literal(OcType *expected);
bool oc_sema_check_int_const_range(OcSemaCtx *ctx, OcSpan span, const OcConstVal *cv,
                                   const OcType *target);
bool oc_sema_check_coerce(OcSemaCtx *ctx, const OcExpr *expr, OcExprInfo *info,
                          OcType *expected, const char *context);
bool oc_sema_eval_const_expr(OcSemaCtx *ctx, const OcExpr *expr, OcType *expected,
                             OcConstVal *out_val, OcType **out_type);
/* Reports an error unless `init` (already checked) is a compile-time constant expression:
 * literals, constants, functions, enum variants, and array / struct / enum-variant literals
 * built from them, combined only with operations that cannot panic. `name` is the constant. */
/* The tuple type `(elems...)`, an interned anonymous struct with fields "0", "1", ... */
OcType *oc_sema_tuple_type(OcSemaCtx *ctx, OcType *const *elems, size_t count);
/* After a call is checked: a call to an `@format` function has its format string checked */
void oc_sema_check_format_call(OcSemaCtx *ctx, const OcExpr *call);

/* Runtime builtins (sema_builtin.c): `@error_name`, `@memcpy`, `@popcount`, ... */
bool oc_sema_is_runtime_builtin(OcStr name);
bool oc_sema_check_runtime_builtin(OcSemaCtx *ctx, const OcExpr *expr, OcType *expected,
                                   OcExprInfo *out);

/* Whether a folded value `val` can stand for a constant of type `ty` (the type is the scalar
 * itself, not e.g. an optional or error union wrapping it, which live in static data) */
bool oc_sema_const_val_fits(const OcType *ty, OcConstVal val);
/* Like oc_sema_check_const_initializer, worded for a global `var` when `is_global_var` */
bool oc_sema_check_static_initializer(OcSemaCtx *ctx, const OcExpr *init, OcStr name, bool is_global_var);
bool oc_sema_check_const_initializer(OcSemaCtx *ctx, const OcExpr *init, OcStr name);
bool oc_sema_check_field_default_const(OcSemaCtx *ctx, const OcExpr *init, OcStr name);

/* Call & method dispatch (sema_call.c) */
bool oc_sema_struct_member_visible(const OcSemaCtx *ctx, const OcStructInfo *si, bool is_pub);
OcExprInfo oc_sema_check_call_expr(OcSemaCtx *ctx, const OcExpr *expr, OcType *expected);

/* Expression checking (sema_expr.c) */
OcExprInfo oc_sema_make_expr_info(OcType *type);
void oc_sema_record_expr_result(OcSemaCtx *ctx, const OcExpr *expr, const OcExprInfo *info);
OcExprInfo oc_sema_check_expr_impl(OcSemaCtx *ctx, const OcExpr *expr, OcType *expected,
                                   bool check_init);
OcExprInfo oc_sema_check_expr(OcSemaCtx *ctx, const OcExpr *expr, OcType *expected);
OcExprInfo oc_sema_check_expr_place(OcSemaCtx *ctx, const OcExpr *expr);
OcExprInfo oc_sema_check_expr_rvalue(OcSemaCtx *ctx, const OcExpr *expr, OcType *expected);
/* `assert` / `@panic` message: a constant string, recorded for lowering */
bool oc_sema_check_panic_message(OcSemaCtx *ctx, const OcExpr *msg);

/* Flow, borrows, ownership, aliasing & escape analysis (sema_borrow.c) */
void oc_flow_init(OcFlowState *f);
void oc_flow_free(OcFlowState *f);
void oc_flow_ensure(OcFlowState *f, size_t count);
void oc_flow_ensure_self_fields(OcFlowState *f, size_t count);
void oc_flow_copy(OcFlowState *dst, const OcFlowState *src);
void oc_flow_merge(OcSemaCtx *ctx, OcFlowState *dst, const OcFlowState *a, const OcFlowState *b);
void oc_flow_merge_moves_into(OcFlowState *dst, const OcFlowState *a, const OcFlowState *b);
void oc_flow_release_scope_borrows(OcSemaCtx *ctx, uint32_t min_depth);
void oc_flow_set_origin(OcSemaCtx *ctx, uint32_t id, OcRefOrigin o, OcSpan span);

OcRefOrigin oc_origin_none(void);
OcRefOrigin oc_origin_merge(OcSemaCtx *ctx, OcRefOrigin a, OcRefOrigin b);
bool oc_type_has_mut_ref(const OcType *t);
const OcLoan *oc_loans_merge(OcSemaCtx *ctx, const OcLoan *a, const OcLoan *b);
const OcLoan *oc_loans_add(OcSemaCtx *ctx, const OcLoan *list, const OcSymbol *root, bool is_mut,
                           bool is_storage, bool has_field, OcStr field, OcSpan span);
/* All loans carried by a value of type `ty` with origin `o` (its direct root becomes a loan) */
const OcLoan *oc_value_loans(OcSemaCtx *ctx, OcRefOrigin o, const OcType *ty, OcSpan span);
const OcSymbol *oc_sema_loan_root(const OcSemaCtx *ctx, const OcLoan *l);
void oc_sema_record_local_borrow(OcSemaCtx *ctx, uint32_t holder_id, const OcType *ty,
                                 OcRefOrigin origin, OcSpan span);

bool oc_sema_check_borrow(OcSemaCtx *ctx, const OcSymbol *root, bool has_field, OcStr field,
                          bool is_mut, OcSpan span);
bool oc_sema_check_direct_mutation_while_borrowed(OcSemaCtx *ctx, const OcSymbol *root,
                                                  bool has_field, OcStr field, OcSpan span);
bool oc_sema_check_move_while_borrowed(OcSemaCtx *ctx, const OcSymbol *root,
                                       bool has_field, OcStr field, OcSpan span);
bool oc_sema_check_self_no_moved_fields(OcSemaCtx *ctx, OcSpan span);
void oc_sema_consume_value(OcSemaCtx *ctx, const OcExpr *expr, const OcExprInfo *info);
void oc_sema_check_scope_exit_ownership(OcSemaCtx *ctx, uint32_t min_depth, OcExitKind exit_kind,
                                        OcSpan exit_span, bool is_err_return,
                                        bool is_ambig_err_return);
void oc_sema_check_try_exit_ownership(OcSemaCtx *ctx, OcSpan span);
void oc_sema_check_scope_exit(OcSemaCtx *ctx, uint32_t min_depth, OcSpan span);
void oc_sema_check_loop_backedge_ownership(OcSemaCtx *ctx, const OcFlowState *entry_flow,
                                           const OcFlowState *body_end_flow,
                                           const OcLoopTrack *track, uint32_t loop_depth,
                                           OcSpan loop_span);
void oc_sema_check_escape_return(OcSemaCtx *ctx, OcRefOrigin origin, OcSpan span);
void oc_sema_check_escape_assign(OcSemaCtx *ctx, uint32_t target_depth, const OcSymbol *target_sym,
                                 bool target_through_deref, OcRefOrigin rhs_origin, OcSpan span);
void oc_sema_check_call_arg_aliasing(OcSemaCtx *ctx, const OcCallArgBorrow *borrows, size_t count);
void oc_sema_call_borrow_push(OcSemaCtx *ctx, OcCallBorrowList *list, OcCallArgBorrow b);
void oc_sema_record_arg_borrow_if_any(OcSemaCtx *ctx, const OcExprInfo *arg_info, const OcType *param_ty,
                                      OcSpan arg_span, OcCallBorrowList *borrows,
                                      const OcLoan **result_loans);

/* Reborrows through pointer locals (sema_borrow.c) */
bool oc_sema_is_ref_local(const OcSymbol *sym);
const OcLoan *oc_loans_add_deref(OcSemaCtx *ctx, const OcLoan *list, const OcSymbol *ptr, bool owned,
                                 bool has_field, OcStr field, OcSpan span);
/* Marks the reborrows in `list` whose pointer's target owns memory a value of type `ty` can
 * point into as owned */
const OcLoan *oc_loans_mark_owned(OcSemaCtx *ctx, const OcLoan *list, const OcType *ty,
                                  bool (*may_point_into)(OcSemaCtx *, const OcSymbol *, const OcType *));
const OcLoan *oc_loans_set_deref_field(OcSemaCtx *ctx, const OcLoan *list, uint32_t ptr_id, OcStr field);
/* A call may mutate through a reference: the target of `base` (a pointer local, `self`, or a
 * local holding mutable references; NULL for a temporary), or the locals `target` refers to.
 * Rejects the call while another live value borrows that memory, unless that value is the
 * reference itself or the reference was derived from it. */
void oc_sema_check_mut_use_through(OcSemaCtx *ctx, const OcSymbol *base, bool base_is_ref,
                                   bool has_field, OcStr field, OcRefOrigin target, OcSpan span);
bool oc_sema_root_outlives_function(const OcSymbol *root);

/* Flow-sensitive smart narrowing (sema_narrow.c) */
void oc_narrow_state_init(OcNarrowState *s);
void oc_narrow_state_free(OcNarrowState *s);
void oc_narrow_state_ensure(OcNarrowState *s, size_t count);
void oc_narrow_state_copy(OcNarrowState *dst, const OcNarrowState *src);
void oc_narrow_state_merge(OcNarrowState *dst, const OcNarrowState *a, const OcNarrowState *b);
void oc_narrow_list_free(OcNarrowList *list);
void oc_sema_apply_narrowing(OcSemaCtx *ctx, const OcNarrowList *facts);
void oc_sema_apply_safety_null_facts(OcSemaCtx *ctx, const OcNarrowList *facts);
void oc_sema_extract_null_facts(const OcSemaResult *res, const OcExpr *cond,
                                OcNarrowList *out_true, OcNarrowList *out_false);
OcExprInfo oc_sema_check_cond_with_narrowing(OcSemaCtx *ctx, const OcExpr *cond,
                                             OcNarrowList *out_true, OcNarrowList *out_false);

/* Post-typecheck safety pass: definite init, moves, borrows & escape (sema_safety.c) */
void oc_sema_check_fn_safety(OcSemaCtx *ctx, const OcItem *fn_item);

/* Statement & function body checking (sema_stmt.c) */
void oc_sema_check_stmt(OcSemaCtx *ctx, const OcStmt *stmt);
/* Checks an `if` / `match` / `loop` / block / `unsafe` block used as a value */
OcExprInfo oc_sema_check_value_stmt(OcSemaCtx *ctx, const OcStmt *stmt, OcType *expected);
void oc_yield_init(OcYield *y, OcSemaCtx *ctx, OcType *expected, const char *what);
void oc_yield_free(OcYield *y);
/* Checks a block's statements in the current scope; with `y`, the last one produces a value */
void oc_sema_check_block_stmts(OcSemaCtx *ctx, const OcStmt *block, OcYield *y);
/* Settles the type of the collected values and converts each one to it */
OcExprInfo oc_yield_finalize(OcSemaCtx *ctx, OcYield *y);
void oc_sema_check_block(OcSemaCtx *ctx, const OcStmt *block, OcScopeKind scope_kind);
void oc_sema_check_fn_body(OcSemaCtx *ctx, const OcItem *fn_item, OcType *fn_type,
                           OcStructInfo *owner_struct);

#endif /* OC_SEMA_INTERNAL_H */
