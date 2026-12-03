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
    bool has_break;
    OcFlowState break_flow;
    bool has_continue;
    OcFlowState continue_flow;
    uint32_t scope_depth; /* Loop body scope depth (locals >= this belong to the loop) */
    OcStr label;          /* Loop label, empty if none */
    bool is_loop;         /* A `loop` (the only kind that can produce a value) */
    OcYield *yield;       /* The `loop`'s values when it is used as a value, else NULL */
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
} OcGenericInstEntry;

typedef struct {
    OcGenericInstEntry *entries;
    size_t count;
    size_t cap;
} OcGenericCache;

typedef struct {
    const OcModule *mod;
    const OcSourceFile *source;
    const OcProgram *prog;
    size_t cur_mod_index;
    OcStr cur_module_prefix;
    OcScope *cur_module_scope;
    OcDiagEngine *diag;
    OcSemaResult *res;
    OcScope *scope;

    /* Current function / method context */
    OcStr current_fn_name;
    OcType *current_ret_type;
    OcStructInfo *current_struct;
    OcSymbol *current_self_sym;
    bool current_fn_is_deinit;
    bool in_fn;
    uint32_t fn_scope_depth;

    /* Per-function local symbol table (indexed by local_id) */
    OcSymbol **locals;
    size_t local_count;
    size_t local_cap;

    OcFlowState flow;
    uint32_t loop_depth;
    uint32_t defer_depth;
    uint32_t unsafe_depth;
    size_t active_unsafe_entry_idx;
    bool has_active_unsafe_entry;

    OcLoopTrack *loop_stack;
    size_t loop_stack_count;
    size_t loop_stack_cap;

    /* Function items whose bodies are checked (or being checked): comptime evaluation
     * needs a callee's expression types, so it may check a body ahead of pass 3 */
    OcPtrMap *body_state;

    /* Shared generic instantiation cache & active instantiation call stack */
    OcGenericCache *generic_cache;
    OcInstStack *inst_stack;

    bool had_error;
    bool comptime_consts_ready; /* Pass 2 reached constants whose value needs comptime calls */
} OcSemaCtx;

/* Side-table helpers (sema.c) */
void oc_ptrmap_init(OcPtrMap *map, OcArena *arena, size_t bucket_count);
void oc_ptrmap_put(OcPtrMap *map, OcArena *arena, const void *key, const void *val);
const void *oc_ptrmap_get(const OcPtrMap *map, const void *key);

/* Diagnostic & audit helpers (sema.c) */
void oc_sema_error(OcSemaCtx *ctx, OcSpan span, const char *fmt, ...);
/* Type-checks `fn_item`'s body now if pass 3 has not reached it yet. Returns false when the
 * body is still being checked further up the stack (a cyclic comptime dependency). */
bool oc_sema_ensure_fn_body_checked(OcSemaCtx *ctx, const OcItem *fn_item, OcType *fn_type,
                                    OcStructInfo *owner_struct);
bool oc_sema_ensure_fn_body_checked_in_scope(OcSemaCtx *ctx, const OcItem *fn_item, OcType *fn_type,
                                             OcStructInfo *owner_struct, OcScope *fn_parent_scope);
void oc_sema_check_struct_attrs(OcSemaCtx *ctx, const OcItem *item, OcStructInfo *info);
OcType *oc_sema_resolve_fn_signature(OcSemaCtx *ctx, const OcItem *fn_item,
                                     OcStructInfo *owner_struct,
                                     OcSelfKind *out_self_kind);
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
void oc_sema_warning(OcSemaCtx *ctx, OcSpan span, const char *fmt, ...);
void oc_sema_note(OcSemaCtx *ctx, OcSpan span, const char *fmt, ...);

size_t oc_sema_add_unsafe_entry(OcSemaCtx *ctx, OcUnsafeKind kind, OcSpan span,
                                OcStr enclosing_fn, OcStr detail);
void oc_sema_record_unsafe_op(OcSemaCtx *ctx, uint32_t op_flag, OcSpan span, const char *desc);

/* Type resolution & compatibility (sema.c) */
OcType *oc_sema_resolve_type(OcSemaCtx *ctx, const OcTypeNode *node);
OcSymbol *oc_sema_alloc_symbol(OcSemaCtx *ctx, OcSymbolKind kind, OcStr name, OcSpan span);
uint32_t oc_sema_register_local(OcSemaCtx *ctx, OcSymbol *sym, OcInitState init);

/* Coercion / assignability check. Returns true if `src` can be used where `dst` is expected. */
bool oc_sema_is_assignable(const OcType *dst, const OcType *src);
/* Reports a smart type-mismatch diagnostic with cast / unwrap / mutability hints. */
void oc_sema_report_type_mismatch(OcSemaCtx *ctx, OcSpan span, const char *context,
                                  const OcType *expected, const OcType *actual);

/* Literal & constant helpers (sema_expr.c) */
bool oc_parse_int_literal(OcStr lex, uint64_t *out_val);
bool oc_parse_char_literal(OcStr lex, uint32_t *out_codepoint);
OcType *oc_sema_default_type(OcSemaCtx *ctx, OcType *t);
/* Reports an error unless `init` (already checked) is a compile-time constant expression:
 * literals, constants, functions, enum variants, and array / struct / enum-variant literals
 * built from them, combined only with operations that cannot panic. `name` is the constant. */
bool oc_sema_check_const_initializer(OcSemaCtx *ctx, const OcExpr *init, OcStr name);
/* Resolves a top-level constant on first use (forward references, dependency order) */
void oc_sema_resolve_const_sym(OcSemaCtx *ctx, OcSymbol *sym);
bool oc_sema_eval_const_expr(OcSemaCtx *ctx, const OcExpr *expr, OcType *expected,
                             OcConstVal *out_val, OcType **out_type);

/* Expression checking (sema_expr.c) */
OcExprInfo oc_sema_check_expr(OcSemaCtx *ctx, const OcExpr *expr, OcType *expected);
OcExprInfo oc_sema_check_expr_place(OcSemaCtx *ctx, const OcExpr *expr);
OcExprInfo oc_sema_check_expr_rvalue(OcSemaCtx *ctx, const OcExpr *expr, OcType *expected);
bool oc_sema_check_coerce(OcSemaCtx *ctx, const OcExpr *expr, OcExprInfo *info,
                          OcType *expected, const char *context);

/* Ownership & move helpers (sema_stmt.c) */
bool oc_sema_check_move_while_borrowed(OcSemaCtx *ctx, const OcSymbol *root,
                                       bool has_field, OcStr field, OcSpan span);
bool oc_sema_check_self_no_moved_fields(OcSemaCtx *ctx, OcSpan span);
void oc_sema_consume_value(OcSemaCtx *ctx, const OcExpr *expr, const OcExprInfo *info);
void oc_sema_check_try_exit_ownership(OcSemaCtx *ctx, OcSpan span);
void oc_sema_check_scope_exit(OcSemaCtx *ctx, uint32_t min_depth, OcSpan span);
void oc_flow_merge_moves_into(OcFlowState *dst, const OcFlowState *a, const OcFlowState *b);

/* Flow, narrowing, aliasing & escape helpers (sema_stmt.c) */
void oc_flow_init(OcFlowState *f);
void oc_flow_free(OcFlowState *f);
void oc_flow_ensure(OcFlowState *f, size_t count);
void oc_flow_copy(OcFlowState *dst, const OcFlowState *src);
void oc_flow_merge(OcSemaCtx *ctx, OcFlowState *dst, const OcFlowState *a, const OcFlowState *b);
void oc_flow_release_scope_borrows(OcSemaCtx *ctx, uint32_t min_depth);

OcRefOrigin oc_origin_none(void);
OcRefOrigin oc_origin_merge(OcSemaCtx *ctx, OcRefOrigin a, OcRefOrigin b);
/* Borrow tracking through values (sema_stmt.c) */
bool oc_type_has_mut_ref(const OcType *t);
const OcLoan *oc_loans_merge(OcSemaCtx *ctx, const OcLoan *a, const OcLoan *b);
const OcLoan *oc_loans_add(OcSemaCtx *ctx, const OcLoan *list, const OcSymbol *root, bool is_mut,
                           bool is_storage, bool has_field, OcStr field, OcSpan span);
/* All loans carried by a value of type `ty` with origin `o` (its direct root becomes a loan) */
const OcLoan *oc_value_loans(OcSemaCtx *ctx, OcRefOrigin o, const OcType *ty, OcSpan span);
bool oc_sema_check_borrow(OcSemaCtx *ctx, const OcSymbol *root, bool has_field, OcStr field,
                          bool is_mut, OcSpan span);
void oc_sema_check_escape_return(OcSemaCtx *ctx, OcRefOrigin origin, OcSpan span);
void oc_sema_check_escape_assign(OcSemaCtx *ctx, uint32_t target_depth, const OcSymbol *target_sym,
                                 bool target_through_deref, OcRefOrigin rhs_origin, OcSpan span);

void oc_narrow_list_free(OcNarrowList *list);
void oc_sema_apply_narrowing(OcSemaCtx *ctx, const OcNarrowList *facts);
OcExprInfo oc_sema_check_cond_with_narrowing(OcSemaCtx *ctx, const OcExpr *cond,
                                             OcNarrowList *out_true, OcNarrowList *out_false);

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
/* `assert` / `@panic` message: a constant string, recorded for lowering */
bool oc_sema_check_panic_message(OcSemaCtx *ctx, const OcExpr *msg);
bool oc_sema_check_field_default_const(OcSemaCtx *ctx, const OcExpr *init, OcStr name);
/* Struct field defaults (`name: T = value`): checked once the struct's members exist */
void oc_sema_check_field_defaults(OcSemaCtx *ctx, const OcItem *item, OcStructInfo *info);
void oc_sema_check_block(OcSemaCtx *ctx, const OcStmt *block, OcScopeKind scope_kind);
void oc_sema_check_fn_body(OcSemaCtx *ctx, const OcItem *fn_item, OcType *fn_type,
                           OcStructInfo *owner_struct);

#endif /* OC_SEMA_INTERNAL_H */
